/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_DRIVER_H
#define XPP_BT_DRIVER_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <utility>

#include <xpp/box.h>
#include <xpp/bt/file_store.h>
#include <xpp/bt/job.h>
#include <xpp/bt/state.h>
#include <xpp/c_string.h>
#include <xpp/promise/relay.h>
#include <xpp/scheduler.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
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
  uint64_t     control_turn                        = 0;
  uint64_t     removing                            = 0;
  uint8_t      retry_ms[xBtJobKind_CloseStore + 1] = {};

  xErrno report(xBtSession session, uint64_t now, const xBtJobInfo &job, Outcome &out) {
    auto &delay = retry_ms[job.kind];
    if (out.value.status == xErrno_Again && now < UINT64_MAX - 1) {
      // Pending promises supply their own wake. A synchronous rejection
      // without a readiness signal gets a bounded, per-resource backoff.
      delay   = delay ? std::min(64, 2 * delay) : 1;
      auto at = std::min<uint64_t>(UINT64_MAX - 1, xpp::_::deadline_after(now, delay));
      return xBtDeferJob(session, now, job.id, at);
    }
    delay = 0;
    if (out.value.status == xErrno_Again) out.value.status = xErrno_SysError;
    return xBtHandleJobResult(session, now, job.id, out.result());
  }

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
    // A real wake can coincide with a yield between two slices. Remember it
    // until the sweep ends so a ready prefix is revisited before parking.
    xpp::_::WaitRelay::Scope route(cx, m_wakes);
    m_state->driver.register_by_ref(cx.waker());
    m_now = m_owner->clock.now();
    if (!m_bound && !bind(cx)) return m_ended ? Option<Void>(Void{}) : Option<Void>(none);
    if (m_phase == Phase::Begin) {
      m_wakes.destination().notified.store(false, std::memory_order_relaxed);
      ++m_turn;
      begin_commands();
    }
    if (!m_closing && m_state->closing) {
      m_closing = true;
      m_accept.reset();
      m_listener = none;
      m_status   = xBtClose(m_session);
      m_progress = m_recheck = true;
    }
    if (!m_status && m_alarm.due(m_now)) {
      m_status   = xBtHandleTimeout(m_session, m_now);
      m_progress = true;
    }
    advance(cx);
    if (m_ended) return Void{};
    if (cx.failed()) return none;
    // A continuously readable connection must not prevent a newly created
    // protocol deadline from being armed.
    uint64_t deadline = UINT64_MAX;
    if (!m_status) {
      auto rc = xBtPollTimeout(m_session, &deadline);
      if (rc != xErrno_Again) m_status = rc;
    }
    if (m_status) {
      finish(from_status(m_status));
      return Void{};
    }
    m_alarm.arm(cx, deadline);
    route.detach();
    if (m_phase != Phase::Begin || m_progress ||
        m_wakes.destination().notified.load(std::memory_order_acquire))
      cx.reschedule();
    return none;
  }

private:
  using Accepted = Pair<net::TcpStream, net::SocketAddr>;

  enum class Phase {
    Begin,
    Commands,
    Completions,
    Sockets,
    Utp,
    WebTorrent,
    Streams,
    Results,
    Jobs,
    Writes,
    Events
  };

  // Only advance the phase after consuming its slice. In particular, a busy
  // storage transfer cannot spend the next turn's credits ahead of its peers.
  void advance(const PromiseContext &cx) {
    while (!m_status && !cx.failed() && cx.remaining_budget()) {
      switch (m_phase) {
      case Phase::Begin:
        return;
      case Phase::Commands:
        if (!scan(cx, m_calls, &Driver::command)) return;
        m_retry_reads = false;
        m_phase       = Phase::Completions;
        break;
      case Phase::Completions:
        if (!scan(cx, m_jobs, &Driver::complete)) return;
        m_phase = Phase::Sockets;
        break;
      case Phase::Sockets:
        // At most one accept and one datagram from each of tracker and DHT.
        if (cx.remaining_budget() < 3) return;
        sockets(cx);
        m_phase = Phase::Utp;
        break;
      case Phase::Utp:
        adapter(cx, m_options.adapters.utp.get());
        m_phase = Phase::WebTorrent;
        break;
      case Phase::WebTorrent:
        adapter(cx, m_options.adapters.webtorrent.get());
        m_phase = Phase::Streams;
        break;
      case Phase::Streams:
        if (!scan(cx, m_connections, &Driver::stream)) return;
        m_phase = Phase::Results;
        break;
      case Phase::Results:
      case Phase::Events:
        if (!results(cx)) return;
        m_phase = m_phase == Phase::Results ? Phase::Jobs : Phase::Begin;
        break;
      case Phase::Jobs:
        jobs(cx);
        m_phase = Phase::Writes;
        break;
      case Phase::Writes:
        writes(cx);
        m_phase = Phase::Events;
        break;
      }
    }
  }

  // Keys are stable across cancellation and removal. Empty polls consume
  // scan space but leave the runtime's progress budget for ready branches.
  template <class T>
  bool scan(const PromiseContext &cx, TreeMap<uint64_t, T> &items,
            bool (Driver::*visit)(const PromiseContext &, uint64_t, T &)) {
    auto     it      = m_cursor ? items.upper_bound(m_cursor) : items.begin();
    unsigned scanned = 0;
    while (it != items.end()) {
      if (!cx.remaining_budget() || cx.failed() || scanned == 64) return false;
      ++scanned;
      auto entry  = *it++;
      m_cursor    = entry.first;
      auto before = cx.remaining_budget();
      if ((this->*visit)(cx, m_cursor, entry.second)) {
        cx.completed(before);
        m_progress = true;
      }
      if (m_status) return false;
    }
    m_cursor = 0;
    return true;
  }

  void begin_commands() {
    constexpr unsigned batch = 32;
    const bool revisit = m_state->withdrawn.exchange(false, std::memory_order_acquire) || m_recheck;
    m_recheck          = false;
    const auto previous = m_sequence;
    auto      &inbox    = m_state->inbox.second;
    for (unsigned i = 0; i < batch; ++i) {
      auto call = inbox.try_pop();
      if (!call) break;
      m_calls.insert(++m_sequence, call.take());
    }
    m_progress = m_sequence - previous == batch && !inbox.empty();
    m_phase    = revisit || previous != m_sequence ? Phase::Commands : Phase::Completions;
    // New arrivals alone don't require revisiting sleeping reads.
    if (!revisit && previous != m_sequence) m_cursor = previous;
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

  void settle(Call &call, Option<Error> error = none) {
    {
      Lock  lock(m_state->gate);
      auto &pending = m_state->pending(call.op);
      XPP_DEBUG_ASSERT(pending, "BitTorrent request released twice");
      --pending;
    }
    call.settle(std::move(error));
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
      if (!text) return settle(call, Error(ErrorKind::InvalidArgument));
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
      return settle(call, failure);
    }
    auto entry  = Arc<Record>::make(call.id, options.mode, std::move(options.files));
    entry->meta = std::move(call.meta);
    xBtGetStats(m_session, call.id, &entry->stats);
    if (!options.storage) options.storage.reset(new FileStore(std::move(options.directory)));
    auto &task = m_tasks.entry(call.id).or_insert(Task(entry, std::move(options.storage)));
    xBtGetHashes(m_session, call.id, &task.hashes[0], &task.hashes[1]);
    task.register_hashes(*m_state->index.lock());
    call.record = entry;
    settle(call);
  }

  bool read(uint64_t ticket, Call &call, Record &record) {
    if (call.read) return false;
    // A request can be refused on bytes even when a smaller one fits. Only
    // the refused request waits for ReadCapacity.
    if (call.started) {
      if (!m_retry_reads && record.stats.state < xBtState_Pausing) return false;
    } else {
      if (!record.meta) {
        if (record.stats.state >= xBtState_StorageError)
          settle(call, Error(record.stats.error));
        else
          settle(call, Error(ErrorKind::MetadataPending, xErrno_Again));
        return true;
      }
      auto length = record.file_length(call.file, call.offset);
      if (!length) {
        settle(call, length.unwrap_err());
        return true;
      }
      call.started = true;
    }
    auto rc =
      xBtReadAt(m_session, call.id, call.file, call.offset, call.size, call.due, &call.read);
    if (rc == xErrno_Again) return false;
    if (rc) {
      // A preceding pause or resume may still be waiting for its state event.
      Stats current;
      if (!xBtGetStats(m_session, call.id, &current) && current.error.kind)
        settle(call, Error(current.error));
      else
        settle(call, from_status(rc));
    } else {
      m_reads.insert(call.read, ticket);
    }
    return true;
  }

  bool start(uint64_t ticket, Call &call) {
    if (m_closing) {
      settle(call, Error(ErrorKind::Closed, xErrno_Cancelled));
      return true;
    }
    if (call.op == Operation::Listening) {
      call.address = m_options.listen;
      settle(call);
      return true;
    }
    if (call.op == Operation::Torrent || call.op == Operation::Magnet) {
      add(call);
      return true;
    }
    auto task = m_tasks.find(call.id);
    if (task == m_tasks.end()) {
      settle(call, Error(ErrorKind::Removed, xErrno_NotFound));
      return true;
    }
    Record     &record = *task->second.record;
    const auto &stats  = record.stats;
    if (call.op == Operation::Read) return read(ticket, call, record);
    // State events are coalesced. A later control for this torrent must wait
    // until the earlier one has observed its own terminal snapshot.
    if (task->second.control_turn == m_turn) return false;
    task->second.control_turn = m_turn;
    if (call.op != Operation::Remove &&
        (stats.state == xBtState_Failed ||
         (stats.state == xBtState_StorageError && call.op != Operation::Resume))) {
      settle(call, Error(stats.error));
      return true;
    }
    if (call.started) {
      if (call.op == Operation::Resume ||
          (call.op == Operation::Pause && stats.state == xBtState_Paused)) {
        settle(call);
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
      if (!rc) task->second.removing = ticket;
      break;
    default:
      break;
    }
    if (rc == xErrno_Busy) return false;
    call.started = true;
    if (rc) settle(call, from_status(rc));
    return true;
  }

  bool command(const PromiseContext &, uint64_t ticket, Arc<Call> &request) {
    auto &call = *request;
    if (call.abandoned.load(std::memory_order_acquire) &&
        (!call.started || call.op == Operation::Read)) {
      if (call.read) xBtCancelRead(m_session, call.read);
      settle(call, Error(ErrorKind::Cancelled, xErrno_Cancelled));
    } else {
      bool progress = start(ticket, call);
      if (!call.done.load()) {
        if (call.op != Operation::Read) m_recheck = true;
        return progress;
      }
    }
    if (call.read) m_reads.remove(call.read);
    m_calls.remove(ticket);
    return true;
  }

  struct Publication {
    Arc<Record>   record;
    Option<Error> closing;
  };

  bool notify(const PromiseContext *cx) {
    if (!m_publication) return true;
    auto &current = m_publication.unwrap();
    Lock  lock(current.record->gate);
    if (!current.record->notify(lock, cx, current.closing)) return false;
    lock.unlock();
    m_publication = none;
    return true;
  }

  void update(const PromiseContext &cx, const xBtEvent &event) {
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
      Option<Error> closing;
      if (m_closing) closing = Error(ErrorKind::Closed, xErrno_Cancelled);
      if (!record.notify(lock, &cx, closing)) m_publication = Publication{entry.record, closing};
    }
    if (event.stats.state == xBtState_Removed) {
      if (m_options.adapters.webtorrent) m_options.adapters.webtorrent->remove(event.torrent);
      auto removing = entry.removing;
      m_tasks.remove(event.torrent);
      Option<Error> failure;
      if (event.stats.error.kind == xBtErrorKind_Storage) {
        failure = Error(event.stats.error);
        if (m_closing && !m_close_error) m_close_error = failure;
      }
      auto call = m_calls.remove(removing);
      if (call) settle(*call.as_deref(), failure);
    }
    if (event.stats.state >= xBtState_Pausing) m_recheck = true;
  }

  bool results(const PromiseContext &cx) {
    if (!notify(&cx)) return false;
    xBtRead result;
    while (cx.remaining_budget() && !xBtPollRead(m_session, &result)) {
      XPP_IF_SOME(ticket, m_reads.remove(result.id)) {
        auto call = m_calls.remove(*ticket).unwrap();
        if (result.len) call->data = Bytes::from(result.data, result.len);
        if (result.error.kind)
          settle(*call, Error(result.error));
        else
          settle(*call);
      }
      xBtReadRelease(&result);
      cx.consume_budget();
      m_progress = true;
    }
    xBtEvent event;
    while (cx.remaining_budget() && !xBtPollEvent(m_session, &event)) {
      cx.consume_budget();
      m_progress = true;
      switch (event.kind) {
      case xBtEventKind_State:
        update(cx, event);
        if (m_publication) return false;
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
        XPP_IF_SOME(job, m_jobs.get(event.job)) {
          job->cancelled = true;
        }
        break;
      case xBtEventKind_ReadCapacity:
        m_retry_reads = m_recheck = true;
        break;
      case xBtEventKind_Closed:
        finish(m_close_error);
        return false;
      }
    }
    return cx.remaining_budget() != 0;
  }

  void jobs(const PromiseContext &cx) {
    for (unsigned i = 0; i < 32 && cx.remaining_budget(); ++i) {
      xBtJob native = nullptr;
      auto   rc     = xBtPollJob(m_session, m_now, m_capacity.ready(), &native);
      if (rc == xErrno_Again) break;
      if (rc) {
        m_status = rc;
        break;
      }
      auto &job = m_jobs.entry(xBtJobGetId(native)).or_insert(Job(native));
      --m_capacity.slots(job.info().kind);
      auto task = m_tasks.find(job.info().torrent);
      XPP_ASSERT(task != m_tasks.end(), "missing BitTorrent job owner");
      job.start(m_workers, *task->second.storage, m_http, m_options.adapters);
      cx.consume_budget();
      m_progress = true;
    }
  }

  bool complete(const PromiseContext &cx, xBtJobId id, Job &job) {
    auto ready = job.poll(cx);
    if (!ready) return false;
    auto       &out  = ready.unwrap();
    const auto &info = job.info();
    ++m_capacity.slots(info.kind);
    auto task = m_tasks.find(info.torrent);
    XPP_ASSERT(task != m_tasks.end(), "missing BitTorrent job owner");
    if (out.value.status == xErrno_Again) m_now = m_owner->clock.now();
    m_status = task->second.report(m_session, m_now, info, out);
    if (!m_status && out.pipe && !job.cancelled) connect(info.conn, std::move(out.pipe));
    m_jobs.remove(id);
    return true;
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

  void sockets(const PromiseContext &cx) {
    if (m_listener && !m_closing) {
      auto before = cx.remaining_budget();
      if (!m_accept) m_accept.start(m_listener.unwrap().accept());
      XPP_IF_SOME(ready, m_accept.poll(cx)) {
        if (*ready && ready->unwrap()) {
          auto    &pair = *ready->unwrap();
          Incoming incoming;
          incoming.peer.address = address(pair.second);
          incoming.pipe.reset(new TcpPipe(std::move(pair.first)));
          accept(std::move(incoming));
        }
        cx.completed(before);
        m_progress = true;
      }
    }
    for (auto *port : {m_tracker.get(), m_dht.get()}) {
      if (!port) continue;
      auto before = cx.remaining_budget();
      if (port->poll(cx, m_session, m_now)) {
        cx.completed(before);
        m_progress = true;
      }
    }
  }

  void adapter(const PromiseContext &cx, Adapter *source) {
    if (!source) return;
    auto before = cx.remaining_budget();
    XPP_IF_SOME(incoming, source->poll(cx)) {
      if (!m_closing) accept(std::move(*incoming));
      cx.completed(before);
      m_progress = true;
    }
  }

  bool stream(const PromiseContext &cx, xBtConnId id, Box<Connection> &connection) {
    return connection->poll(cx, m_session, m_now, id);
  }

  void writes(const PromiseContext &cx) {
    size_t bytes    = 0;
    for (unsigned i = 0; i < 64 && bytes < 256 * 1024 && cx.remaining_budget(); ++i) {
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
      cx.consume_budget();
      m_progress = true;
      bytes += accepted;
    }
  }

  void finish(Option<Error> error) {
    m_ended = true;
    {
      Lock lock(m_state->gate);
      m_state->error   = error;
      m_state->closing = true;
      m_state->commands = m_state->reads = 0;
    }
    m_state->driver.take_waker();
    if (m_wakes.wake) m_wakes.destination().take_waker();
    m_alarm.reset();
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
    notify(nullptr);
    for (auto entry : m_tasks) {
      auto &record = *entry.second.record;
      Lock  lock(record.gate);
      record.ended = true;
      record.notify(lock, nullptr, m_state->close_error());
    }
    m_tasks.clear();
    while (auto call = m_state->inbox.second.try_pop())
      call.as_deref()->settle(m_state->close_error());
    for (auto call : m_calls)
      call.second->settle(m_state->close_error());
    m_reads.clear();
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
  Alarm                                 m_alarm;
  bool                                  m_closing = false, m_ended = false, m_bound = false;
  bool                                  m_retry_reads = false;
  Option<Error>                         m_close_error;
  Option<Publication>                   m_publication;
  xErrno                                m_status = xErrno_Ok;
  xpp::_::WaitRelay                     m_wakes;
  Phase                                 m_phase    = Phase::Begin;
  bool                                  m_progress = false, m_recheck = false;
  uint64_t                              m_turn = 0, m_cursor = 0, m_sequence = 0;
  TreeMap<uint64_t, Arc<Call>>          m_calls;
  TreeMap<xBtReadId, uint64_t>          m_reads;
  TreeMap<TorrentId, Task>              m_tasks;
  TreeMap<xBtConnId, Box<Connection>>   m_connections;
  TreeMap<xBtJobId, Job>                m_jobs;
  Own<DatagramPort>                     m_tracker, m_dht;
  Option<net::TcpListener>              m_listener;
  Pending<io::Result<net::TcpListener>> m_binding;
  Pending<io::Result<net::UdpSocket>>   m_tracker_bind, m_dht_bind;
  Pending<io::Result<void>>             m_utp_bind;
  Pending<io::Result<Accepted>>         m_accept;
};

} // namespace _
} // namespace bt
} // namespace xpp
#endif // XPP_BT_DRIVER_H
