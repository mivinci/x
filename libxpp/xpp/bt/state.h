/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_STATE_H
#define XPP_BT_STATE_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bt/storage.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/list.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>
#include <xpp/sys/mutex.h>
#include <xpp/tree_map.h>

namespace xpp {
namespace bt {
namespace _ {

using Lock = sys::_::Lock;

struct StateWait : sync::_::Waiter {
  uint64_t version = 0;
};

// Only the driver writes the snapshot. Other workers take the gate to
// observe it or register a wait against the same version.
struct Record {
  Record(TorrentId torrent, Mode selection, Vec<FileId> selected)
      : id(torrent), mode(selection), files(std::move(selected)) {
    if (!files.empty()) std::sort(files.begin(), files.end());
  }

  const TorrentId id;
  const Mode      mode;
  Vec<FileId>     files;

  sys::_::Mutex                 gate;
  Stats                         stats = {};
  Option<Metainfo>              meta;
  uint64_t                      version = 1;
  bool                          ended   = false;
  sync::_::WaitQueue<StateWait> waiters;

  // The file table and selection are immutable once metadata is available.
  Result<uint64_t> file_length(FileId file, uint64_t offset) const {
    auto info = meta.unwrap().file(file);
    if (!info || offset > info->length) return err(Error(ErrorKind::InvalidArgument));
    if (mode == Mode::Selected && !std::binary_search(files.begin(), files.end(), file))
      return err(Error(ErrorKind::NotSelected));
    return ok(info->length);
  }

  void notify(Lock &lock) {
    // A wake can synchronously cancel other waits or enqueue a wait for
    // the next version. Never keep a borrowed node across the unlock.
    while (auto *wait = waiters.front()) {
      if (!ended && wait->version == version) break;
      {
        auto waker = waiters.wake(*wait);
        lock.unlock();
        waker.unwrap().wake();
      }
      lock.lock();
    }
  }
};

struct HashOrder {
  bool operator()(const InfoHash &a, const InfoHash &b) const {
    if (a.kind != b.kind) return a.kind < b.kind;
    return std::memcmp(a.bytes, b.bytes, a.kind == xBtHashKind_V1 ? 20 : 32) < 0;
  }
};

enum class Operation {
  Torrent,
  Magnet,
  Read,
  Pause,
  Resume,
  Remove,
  Metadata,
  Finished,
  Listening
};

struct Call {
  explicit Call(Operation operation, TorrentId torrent = 0) : op(operation), id(torrent) {}
  Operation               op;
  TorrentId               id;
  AtomicPromiseWaker      waker;
  std::atomic<bool>       abandoned{false};
  std::atomic<bool>       done{false};
  Option<Error>           failure;
  AddOptions              add;
  Option<Metainfo>        meta;
  String                  magnet;
  Option<Arc<Record>>     record;
  Option<net::SocketAddr> address;
  FileId                  file   = 0;
  uint64_t                offset = 0;
  uint64_t                due    = 0;
  size_t                  size   = 0;
  xBtReadId               read   = 0;
  Bytes                   data;
  bool                    started = false;

  void settle(Option<Error> error = none) {
    failure = std::move(error);
    done.store(true, std::memory_order_release);
    waker.wake();
  }
};

using Inbox = Pair<sync::list::Tx<Arc<Call>>, sync::list::Rx<Arc<Call>>>;
using Index = TreeMap<InfoHash, Arc<Record>, HashOrder>;

// The gate serializes admission with final shutdown. The driver drains the
// preallocated FIFO without holding it. Pending includes already drained calls.
struct Shared {
  static constexpr size_t kLimit = 1024;

  sys::_::Mutex           gate;
  AtomicPromiseWaker      driver;
  Inbox                   inbox   = sync::list::channel<Arc<Call>>(kLimit);
  size_t                  pending = 0;
  Option<Error>           error;
  std::atomic<bool>       closing{false};
  sync::CancellationToken closed;
  sys::Mutex<Index>       index;

  void close() {
    if (!closing.exchange(true)) driver.wake();
  }
};

struct Lease {
  explicit Lease(Arc<Shared> shared) : state(std::move(shared)) {}
  ~Lease() {
    state->close();
  }
  Arc<Shared> state;
};

class Wait : public xpp::_::PromiseNode<Result<void>> {
public:
  Wait(Arc<Lease> lease, Arc<Call> request)
      : m_lease(std::move(lease)), m_call(std::move(request)) {}
  ~Wait() override {
    if (m_sent && !m_call->done.load(std::memory_order_acquire)) {
      m_call->abandoned.store(true, std::memory_order_release);
      m_call->waker.take_waker();
      m_lease->state->driver.wake();
    }
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (!m_sent) {
      auto &state   = *m_lease->state;
      auto  request = m_call;
      Lock  lock(state.gate);
      if (state.closing) {
        if (state.error) return Result<void>(err, state.error.unwrap());
        return Result<void>(err, Error(ErrorKind::Closed, xErrno_Cancelled));
      }
      if (state.pending >= Shared::kLimit || !state.inbox.first.try_push(request))
        return Result<void>(err, Error(ErrorKind::Busy, xErrno_Busy));
      ++state.pending;
      m_sent = true;
      lock.unlock();
      state.driver.wake();
    }
    // The driver may settle the call before this worker registers.
    m_call->waker.register_by_ref(cx.waker());
    if (!m_call->done.load(std::memory_order_acquire)) return none;
    m_call->waker.take_waker();
    XPP_IF_SOME(error, m_call->failure) {
      return Result<void>(err, *error);
    }
    return Result<void>(ok);
  }

private:
  Arc<Lease> m_lease;
  Arc<Call>  m_call;
  bool       m_sent = false;
};

inline Promise<Result<void>> submit(const Arc<Lease> &lease, const Arc<Call> &call) {
  return xpp::_::make_pending<Result<void>, Wait>(nullptr, lease, call);
}

class States final : public xpp::_::StreamSource<Stats> {
public:
  States(Arc<Lease> lease, Arc<Record> record)
      : m_lease(std::move(lease)), m_record(std::move(record)) {}
  ~States() override {
    detach();
  }
  void detach() noexcept override {
    if (!m_lease) return;
    Option<PromiseWaker> old;
    Lock                 lock(m_record->gate);
    old = m_record->waiters.cancel(m_wait);
  }
  xpp::_::StreamStep<Stats> poll_next(const PromiseContext &cx,
                                      xpp::_::StreamBudget &budget) override {
    if (!m_lease) return Option<Stats>(none);
    if (!budget.allow(cx)) return none;
    auto                 waker = cx.waker();
    Option<PromiseWaker> old;
    Lock                 lock(m_record->gate);
    if (m_wait.version == m_record->version) {
      if (m_record->ended) return Option<Stats>(none);
      old = m_record->waiters.register_or_update(m_wait, std::move(waker));
      return none;
    }
    old            = m_record->waiters.wake(m_wait);
    m_wait.version = m_record->version;
    Stats value    = m_record->stats;
    bool  terminal = m_record->ended;
    lock.unlock();
    // Releasing the last lease may wake the driver. Finish this subscription
    // at delivery, even if removal later changes a failed torrent's stats.
    if (terminal) m_lease = none;
    budget.consumed(cx);
    return Option<Stats>(value);
  }

private:
  Option<Arc<Lease>> m_lease;
  Arc<Record>        m_record;
  StateWait          m_wait;
};

} // namespace _
} // namespace bt
} // namespace xpp

#endif // XPP_BT_STATE_H
