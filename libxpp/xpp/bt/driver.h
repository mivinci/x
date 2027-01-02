/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_DRIVER_H
#define XPP_BT_DRIVER_H

#include <utility>

#include <xpp/box.h>
#include <xpp/bt/file_store.h>
#include <xpp/bt/job.h>
#include <xpp/bt/state.h>
#include <xpp/c_string.h>
#include <xpp/hash_set.h>
#include <xpp/scheduler.h>
#include <xpp/task/spawn.h>
#include <xpp/tree_map.h>
#include <xpp/vec.h>

namespace xpp {
namespace bt {
namespace _ {

struct Settings {
  net::SocketAddr      listen = net::SocketAddr::unspecified();
  Limits               limits = {};
  Vec<net::SocketAddr> bootstrap;
  Adapters             adapters;
  size_t               workers = 2;
  Option<http::Client> http;
  Settings() {
    xBtConfigInit(&limits);
  }
};

struct Task {
  Task(Arc<Record> entry, Own<Storage> store)
      : record(std::move(entry)), storage(std::move(store)) {}
  Arc<Record>  record;
  Own<Storage> storage;
  InfoHash     hashes[2] = {};

  void register_hashes(Index &index) const {
    for (const auto &hash : hashes)
      if (hash.kind) index.insert(hash, record);
  }

  void retire_hashes(Index &index) const {
    // A verified hybrid may already have claimed a pending magnet's alias.
    for (const auto &hash : hashes) {
      if (!hash.kind) continue;
      XPP_IF_SOME(owner, index.get(hash)) {
        if (*owner == record) index.remove(hash);
      }
    }
  }
};

class Driver : public xpp::_::PromiseNode<void> {
public:
  Driver(Arc<Shared> state, xBtSession session, Settings settings, http::Client client)
      : m_owner(xpp::_::current_loop()), m_state(std::move(state)), m_session(session),
        m_options(std::move(settings)), m_http(std::move(client)),
        m_workers(m_options.workers, m_options.limits.max_jobs),
        m_capacity(m_options.limits.max_jobs, m_options.workers) {
    m_binding.start(net::TcpListener::bind(m_options.listen));
  }

  ~Driver() override {
    if (!m_ended) finish(Error(ErrorKind::Closed, xErrno_Cancelled));
  }

  Option<Void> poll(const PromiseContext &cx) override {
    m_state->driver.register_by_ref(cx.waker());
    m_now = m_owner->clock.now();
    if (!m_bound && !bind(cx)) return m_ended ? Option<Void>(Void{}) : Option<Void>(none);
    bool progress = false;
    drain_inbox();
    if (!m_closing && m_state->closing) {
      m_closing = true;
      m_accept.reset();
      m_listener = none;
      xBtClose(m_session);
      progress = true;
    }
    if (m_timer && m_timer.poll(cx)) {
      m_deadline = UINT64_MAX;
      m_status   = xBtHandleTimeout(m_session, m_now);
      progress   = true;
    }
    progress |= commands();
    progress |= completions(cx);
    progress |= network(cx);
    progress |= results();
    if (m_ended) return Void{};
    progress |= jobs();
    progress |= writes();
    progress |= results();
    if (m_ended) return Void{};
    if (m_status) {
      finish(from_status(m_status));
      return Void{};
    }
    // A continuously readable connection must not prevent a newly created
    // protocol deadline from being armed.
    arm(cx);
    if (progress) cx.reschedule();
    return none;
  }

private:
  using Accepted = Pair<net::TcpStream, net::SocketAddr>;

  void drain_inbox() {
    while (auto call = m_state->inbox.second.try_pop())
      m_calls.push(call.take());
  }

  bool bind(const PromiseContext &cx) {
    if (m_binding) {
      auto done = m_binding.poll(cx);
      if (!done) return false;
      auto &result = done.unwrap();
      if (!result || !result.unwrap()) return failed_bind();
      m_listener  = std::move(*result.unwrap());
      auto actual = m_listener.unwrap().local_addr();
      if (!actual) return failed_bind();
      m_options.listen = actual.unwrap();
      report_port(xBtEndpoint_Stream, m_options.listen);
      auto udp = net::SocketAddr::from(net::SocketAddrV4::from(m_options.listen.as_v4().ip(), 0));
      m_tracker_bind.start(net::UdpSocket::bind(udp));
      if (m_options.limits.enable_dht) {
        auto dht = net::SocketAddrV4::from(udp.as_v4().ip(), m_options.limits.dht_port);
        m_dht_bind.start(net::UdpSocket::bind(net::SocketAddr::from(dht)));
      }
      if (m_options.adapters.utp) m_utp_bind.start(m_options.adapters.utp->start(m_options.listen));
    }
    if (!bind_udp(cx, m_tracker_bind, xBtEndpoint_Tracker, m_tracker) ||
        !bind_udp(cx, m_dht_bind, xBtEndpoint_Dht, m_dht))
      return false;
    if (m_utp_bind) {
      auto done = m_utp_bind.poll(cx);
      if (!done) return false;
      if (!done.unwrap() || !done.unwrap().unwrap()) return failed_bind();
    }
    for (const auto &node : m_options.bootstrap) {
      auto endpoint = address(node);
      if (xBtAddDhtNode(m_session, &endpoint)) return failed_bind();
    }
    m_bound = true;
    return true;
  }

  bool failed_bind() {
    finish(Error(ErrorKind::Network, xErrno_SysError));
    return false;
  }

  void report_port(xBtEndpoint endpoint, net::SocketAddr addr) {
    xBtInput input = {};
    input.kind     = xBtInputKind_Listening;
    input.endpoint = endpoint;
    input.address  = address(addr);
    xBtHandleEvent(m_session, m_now, &input);
  }

  bool bind_udp(const PromiseContext &cx, Pending<io::Result<net::UdpSocket>> &op,
                xBtEndpoint endpoint, Own<DatagramPort> &port) {
    if (!op) return true;
    auto done = op.poll(cx);
    if (!done) return false;
    auto &result = done.unwrap();
    if (!result || !result.unwrap()) return failed_bind();
    auto &socket = *result.unwrap();
    auto  local  = socket.local_addr();
    if (!local) return failed_bind();
    report_port(endpoint, local.unwrap());
    port.reset(new DatagramPort(endpoint, std::move(socket)));
    return true;
  }

  void arm(const PromiseContext &cx) {
    uint64_t deadline;
    if (xBtPollTimeout(m_session, &deadline)) {
      m_deadline = UINT64_MAX;
      m_timer.reset();
      return;
    }
    if (m_timer && m_deadline == deadline) return;
    m_deadline = deadline;
    m_timer.start(after(delay_ms(m_now, deadline)));
    if (m_timer.poll(cx)) {
      m_deadline = UINT64_MAX;
      m_status   = xBtHandleTimeout(m_session, m_now);
      cx.reschedule();
    }
  }

  void add(Call &call) {
    auto        &options = call.add;
    Vec<xBtPeer> peers;
    for (const auto &peer : options.peers) {
      xBtPeer value   = {};
      value.address   = address(peer.address);
      value.transport = static_cast<xBtTransport>(peer.transport);
      peers.push(value);
    }
    Vec<CString>      urls;
    Vec<const char *> trackers;
    for (const auto &tracker : options.trackers) {
      auto text = CString::from_string(tracker);
      if (!text) return call.settle(Error(ErrorKind::InvalidArgument));
      urls.push(std::move(*text));
    }
    for (const auto &url : urls)
      trackers.push(url.c_str());
    xBtAddOptions native  = {};
    native.mode           = static_cast<xBtMode>(options.mode);
    native.files          = options.files.data();
    native.file_count     = options.files.len();
    native.peers          = peers.data();
    native.peer_count     = peers.len();
    native.trackers       = trackers.data();
    native.tracker_count  = trackers.len();
    native.discovery      = static_cast<xBtDiscovery>(options.discovery);
    native.upload         = options.upload;
    native.seed           = options.seed;
    native.check_existing = options.check_existing;
    xErrno rc;
    if (call.op == Operation::Magnet) {
      auto bytes = call.magnet.as_bytes();
      rc         = xBtAddMagnet(m_session, m_now, reinterpret_cast<const char *>(bytes.data()),
                                bytes.size(), &native, &call.id);
    } else {
      rc = xBtAddTorrent(m_session, m_now, call.meta.unwrap().native_handle(), &native, &call.id);
    }
    if (rc) {
      Error failure = from_status(rc);
      if (rc == xErrno_AlreadyExists) failure.duplicate = call.id;
      if (rc == xErrno_NotFound) failure.kind = ErrorKind::NoDiscoverySource;
      if (rc == xErrno_InvalidArg && call.id) failure.kind = ErrorKind::IdentityMismatch;
      return call.settle(failure);
    }
    auto entry  = Arc<Record>::make(call.id, options.mode, std::move(options.files));
    entry->meta = std::move(call.meta);
    xBtGetStats(m_session, call.id, &entry->stats);
    if (!options.storage) options.storage.reset(new FileStore(std::move(options.directory)));
    auto &task = m_tasks.entry(call.id).or_insert(Task(entry, std::move(options.storage)));
    xBtGetHashes(m_session, call.id, &task.hashes[0], &task.hashes[1]);
    task.register_hashes(*m_state->index.lock());
    call.record = entry;
    call.settle();
  }

  bool read(Call &call, Record &record) {
    if (!record.meta) {
      call.settle(Error(ErrorKind::MetadataPending, xErrno_Again));
      return true;
    }
    auto length = record.file_length(call.file, call.offset);
    if (!length) {
      call.settle(length.unwrap_err());
      return true;
    }
    auto rc =
      xBtReadAt(m_session, call.id, call.file, call.offset, call.size, call.due, &call.read);
    if (rc == xErrno_Again) return false;
    if (rc)
      call.settle(record.stats.error.kind ? Error(record.stats.error) : from_status(rc));
    else
      call.started = true;
    return true;
  }

  bool start(Call &call) {
    if (m_closing) {
      call.settle(Error(ErrorKind::Closed, xErrno_Cancelled));
      return true;
    }
    if (call.op == Operation::Listening) {
      call.address = m_options.listen;
      call.settle();
      return true;
    }
    if (call.op == Operation::Torrent || call.op == Operation::Magnet) {
      add(call);
      return true;
    }
    auto task = m_tasks.find(call.id);
    if (task == m_tasks.end()) {
      if (call.op == Operation::Remove && call.started)
        call.settle();
      else
        call.settle(Error(ErrorKind::Removed, xErrno_NotFound));
      return true;
    }
    Record     &record = *task->second.record;
    const auto &stats  = record.stats;
    if (call.op == Operation::Metadata && record.meta) {
      call.meta = record.meta;
      call.settle();
      return true;
    }
    if (call.op != Operation::Remove &&
        (stats.state == xBtState_Failed ||
         (stats.state == xBtState_StorageError && call.op != Operation::Resume))) {
      call.settle(Error(stats.error));
      return true;
    }
    if (call.op == Operation::Finished) {
      if (record.mode == Mode::OnDemand)
        call.settle(Error(ErrorKind::InvalidState, xErrno_InvalidState));
      else if (stats.state == xBtState_Completed)
        call.settle();
      else
        return false;
      return true;
    }
    if (call.op == Operation::Metadata) return false;
    if (call.op == Operation::Read) return !call.started && read(call, record);
    if (call.started) {
      if (call.op == Operation::Resume ||
          (call.op == Operation::Pause && stats.state == xBtState_Paused)) {
        call.settle();
        return true;
      }
      return false;
    }
    xErrno rc = xErrno_Ok;
    switch (call.op) {
    case Operation::Pause:
      rc = xBtPause(m_session, call.id);
      break;
    case Operation::Resume:
      rc = xBtResume(m_session, call.id);
      break;
    case Operation::Remove:
      rc = xBtRemove(m_session, call.id);
      break;
    default:
      break;
    }
    if (rc == xErrno_Busy) return false;
    call.started = true;
    if (rc) call.settle(from_status(rc));
    return true;
  }

  bool commands() {
    bool   progress = false;
    size_t before   = m_calls.len();
    // State events are coalesced. A later command for the same torrent must
    // wait until the earlier one has observed its own terminal snapshot.
    HashSet<TorrentId> controls;
    m_calls.retain([&](const Arc<Call> &request) {
      auto      &call = *request;
      const bool control =
        call.op == Operation::Pause || call.op == Operation::Resume || call.op == Operation::Remove;
      if (call.abandoned.load(std::memory_order_acquire) && !(control && call.started)) {
        if (call.read && !call.done.load()) xBtCancelRead(m_session, call.read);
        return false;
      }
      if (call.done.load()) return false;
      if (!control || controls.insert(call.id)) progress |= start(call);
      return !call.done.load();
    });
    size_t completed = before - m_calls.len();
    if (completed) {
      Lock lock(m_state->gate);
      m_state->pending -= completed;
    }
    return progress;
  }

  void update(const xBtEvent &event) {
    auto task = m_tasks.find(event.torrent);
    if (task == m_tasks.end()) return;
    auto       &entry  = task->second;
    auto       &record = *entry.record;
    xBtMetainfo meta   = nullptr;
    bool retire = record.stats.state < xBtState_Failed && event.stats.state >= xBtState_Failed;
    if (!record.meta && event.stats.state < xBtState_Failed &&
        !xBtGetMetainfo(m_session, event.torrent, &meta))
      xBtGetHashes(m_session, event.torrent, &entry.hashes[0], &entry.hashes[1]);
    {
      Lock lock(record.gate);
      // Only identity transitions also take the index lock. Lookup never
      // takes a record lock, and both locks are released before waking.
      if (meta) {
        record.meta = Metainfo::adopt(meta);
        entry.register_hashes(*m_state->index.lock());
      }
      if (retire) entry.retire_hashes(*m_state->index.lock());
      record.stats = event.stats;
      record.ended = event.stats.state == xBtState_Removed || event.stats.state == xBtState_Failed;
      ++record.version;
      record.notify(lock);
    }
    if (event.stats.state == xBtState_Removed) {
      if (m_options.adapters.webtorrent) m_options.adapters.webtorrent->remove(event.torrent);
      m_tasks.remove(event.torrent);
      Option<Error> failure;
      if (event.stats.error.kind == xBtErrorKind_Storage) {
        failure = Error(event.stats.error);
        if (m_closing && !m_close_error) m_close_error = failure;
      }
      for (auto &call : m_calls) {
        if (call->id == event.torrent && call->op == Operation::Remove && call->started &&
            !call->done.load())
          call->settle(failure);
      }
    }
  }

  bool results() {
    bool    progress = false;
    xBtRead result;
    while (!xBtPollRead(m_session, &result)) {
      for (auto &call : m_calls) {
        if (!call->read || call->read != result.id) continue;
        if (result.error.kind)
          call->settle(Error(result.error));
        else {
          if (result.len) call->data = Bytes::from(result.data, result.len);
          call->settle();
        }
        break;
      }
      xBtReadRelease(&result);
      progress = true;
    }
    xBtEvent event;
    while (!xBtPollEvent(m_session, &event)) {
      progress = true;
      switch (event.kind) {
      case xBtEventKind_State:
        update(event);
        break;
      case xBtEventKind_CloseConnection:
        m_connections.remove(event.conn);
        break;
      case xBtEventKind_ResumeInput: {
        auto it = m_connections.find(event.conn);
        if (it != m_connections.end()) it->second->resume();
        break;
      }
      case xBtEventKind_CancelJob:
        for (auto &job : m_jobs)
          if (job.info().id == event.job) job.cancelled = true;
        break;
      case xBtEventKind_ReadCapacity:
        break; // Retry waiting reads on the next poll.
      case xBtEventKind_Closed:
        finish(m_close_error);
        return true;
      }
    }
    return progress;
  }

  bool jobs() {
    bool progress = false;
    for (unsigned i = 0; i < 32; ++i) {
      xBtJob native = nullptr;
      auto   rc     = xBtPollJob(m_session, m_now, m_capacity.ready(), &native);
      if (rc == xErrno_Again) break;
      if (rc) {
        m_status = rc;
        break;
      }
      m_jobs.push(Job(native));
      auto &job = m_jobs.last().unwrap();
      --m_capacity.slots(job.info().kind);
      auto task = m_tasks.find(job.info().torrent);
      XPP_ASSERT(task != m_tasks.end(), "missing BitTorrent job owner");
      job.start(m_now, m_workers, *task->second.storage, m_http, m_options.adapters);
      progress = true;
    }
    return progress;
  }

  bool completions(const PromiseContext &cx) {
    bool progress = false;
    m_jobs.retain([&](Job &job) {
      auto ready = job.poll(cx);
      if (!ready) return true;
      auto       &out  = ready.unwrap();
      const auto &info = job.info();
      ++m_capacity.slots(info.kind);
      auto rc = xBtHandleJobResult(m_session, m_now, info.id, out.result());
      if (!rc && out.pipe && !job.cancelled) connect(info.conn, std::move(out.pipe));
      if (rc) m_status = rc;
      progress = true;
      return false;
    });
    return progress;
  }

  void connect(xBtConnId id, Own<Pipe> pipe) {
    // A pending read borrows the connection's input buffer across polls.
    m_connections.insert(id, Box<Connection>::from_raw(new Connection(std::move(pipe))));
  }

  void accept(Incoming incoming) {
    xBtConnId id;
    auto      rc = incoming.torrent
                     ? xBtAttach(m_session, m_now, incoming.torrent, incoming.peer.identity, &id)
                     : xBtAccept(m_session, m_now, &incoming.peer, &id);
    if (!rc) connect(id, std::move(incoming.pipe));
  }

  bool network(const PromiseContext &cx) {
    bool progress = false;
    if (m_listener && !m_closing) {
      if (!m_accept) m_accept.start(m_listener.unwrap().accept());
      XPP_IF_SOME(ready, m_accept.poll(cx)) {
        if (*ready && ready->unwrap()) {
          auto    &pair = *ready->unwrap();
          Incoming incoming;
          incoming.peer.address = address(pair.second);
          incoming.pipe.reset(new TcpPipe(std::move(pair.first)));
          accept(std::move(incoming));
        }
        progress = true;
      }
    }
    for (auto *adapter : {m_options.adapters.utp.get(), m_options.adapters.webtorrent.get()}) {
      if (!adapter) continue;
      XPP_IF_SOME(incoming, adapter->poll(cx)) {
        if (!m_closing) accept(std::move(*incoming));
        progress = true;
      }
    }
    for (auto item : m_connections)
      progress |= item.second->poll(cx, m_session, m_now, item.first);
    if (m_tracker) progress |= m_tracker->poll(cx, m_session, m_now);
    if (m_dht) progress |= m_dht->poll(cx, m_session, m_now);
    return progress;
  }

  bool writes() {
    bool   progress = false;
    size_t bytes    = 0;
    for (unsigned i = 0; i < 64 && bytes < 256 * 1024; ++i) {
      xBtWrite write;
      auto     rc = xBtPollWrite(m_session, m_now, &write);
      if (rc == xErrno_Again) break;
      if (rc) {
        m_status = rc;
        break;
      }
      size_t accepted = 0;
      xErrno status   = xErrno_NotFound;
      if (write.endpoint == xBtEndpoint_Stream) {
        auto it = m_connections.find(write.conn);
        if (it != m_connections.end()) status = it->second->send(write, accepted);
      } else {
        auto *port = write.endpoint == xBtEndpoint_Tracker ? m_tracker.get() : m_dht.get();
        if (port) status = port->send(write, accepted);
      }
      rc = xBtHandleWriteResult(m_session, m_now, write.id, status, accepted);
      if (rc) {
        m_status = rc;
        break;
      }
      progress = true;
      bytes += accepted;
    }
    return progress;
  }

  void finish(Option<Error> error) {
    m_ended = true;
    {
      Lock lock(m_state->gate);
      m_state->error   = error;
      m_state->closing = true;
      m_state->pending = 0;
    }
    drain_inbox();
    m_state->driver.take_waker();
    m_timer.reset();
    m_accept.reset();
    m_connections.clear();
    m_jobs.clear();
    m_listener = none;
    m_tracker.reset();
    m_dht.reset();
    m_options.adapters = Adapters();
    xBtDestroy(m_session);
    m_session = nullptr;
    // On forced loop shutdown some torrents never received a removal
    // event. End their streams without manufacturing another snapshot.
    auto retired = std::move(*m_state->index.lock());
    for (auto entry : m_tasks) {
      auto &record = *entry.second.record;
      Lock  lock(record.gate);
      record.ended = true;
      record.notify(lock);
    }
    m_tasks.clear();
    for (auto &call : m_calls) {
      if (call->done.load()) continue;
      if (error)
        call->settle(error);
      else
        call->settle(Error(ErrorKind::Closed, xErrno_Cancelled));
    }
    m_calls.clear();
    // Publish the final error to all present and future close observers.
    m_state->closed.cancel();
  }

  xpp::_::LoopRef                       m_owner;
  Arc<Shared>                           m_state;
  xBtSession                            m_session;
  Settings                              m_options;
  http::Client                          m_http;
  WorkPool                              m_workers;
  JobCapacity                           m_capacity;
  uint64_t                              m_now      = 0;
  uint64_t                              m_deadline = UINT64_MAX;
  bool                                  m_closing = false, m_ended = false, m_bound = false;
  Option<Error>                         m_close_error;
  xErrno                                m_status = xErrno_Ok;
  Vec<Arc<Call>>                        m_calls;
  TreeMap<TorrentId, Task>              m_tasks;
  TreeMap<xBtConnId, Box<Connection>>   m_connections;
  Vec<Job>                              m_jobs;
  Own<DatagramPort>                     m_tracker, m_dht;
  Option<net::TcpListener>              m_listener;
  Pending<io::Result<net::TcpListener>> m_binding;
  Pending<io::Result<net::UdpSocket>>   m_tracker_bind, m_dht_bind;
  Pending<io::Result<void>>             m_utp_bind;
  Pending<io::Result<Accepted>>         m_accept;
  Pending<void>                         m_timer;
};

} // namespace _
} // namespace bt
} // namespace xpp
#endif // XPP_BT_DRIVER_H
