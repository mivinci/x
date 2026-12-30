/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * signal.h - asynchronous process signals on an xpp event loop.
 */

#ifndef XPP_SIGNAL_H
#define XPP_SIGNAL_H

#include <csignal>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/scheduler.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>
#include <xpp/task/state.h>

#include <x/base/event.h>
#include <x/base/list.h>

namespace xpp {
namespace signal {

namespace _ {

struct Receiver : sync::_::Waiter {
  uint64_t seen;
};

struct State final : xpp::_::LoopTask, xpp::_::ReadyTask {
  explicit State(xEventLoop loop) : loop(loop), owner(xpp::_::LoopState::get(loop)) {
    cancel   = [](LoopTask *entry) { static_cast<State *>(entry)->close(true); };
    dispatch = [](xpp::_::ReadyTask *entry, bool) {
      auto *state = static_cast<State *>(entry);
      // Loop teardown can retire the registration before draining the queue.
      auto keep = state->queued.take();
      state->close(true);
    };
  }

  xErrno open(const Arc<State> &self, int first, int second) {
    auto rc = xSignalSubscribe(first, notify, this, &primary);
    if (rc != xErrno_Ok) return rc;
    if (second) {
      rc = xSignalSubscribe(second, notify, this, &secondary);
      if (rc != xErrno_Ok) {
        xSignalUnsubscribe(primary);
        return rc;
      }
    }
    registration = self;
    owner->track(this);
    return xErrno_Ok;
  }

  // Only the owner touches native handles. A remote close cancels receivers
  // immediately and holds the caller's join open through deregistration.
  void close(bool retiring = false) {
    Option<Arc<State>> keep;
    sys::_::Lock       lock(gate);
    if (!registration || (closed && !retiring)) return;
    closed = true;
    if (owner->is_owner()) {
      keep = registration.take();
      lock.unlock();
      xListDel(this);
      const bool rebind = loop != xEventLoopCurrent();
      if (rebind) xEventLoopEnter(loop);
      if (secondary) xSignalUnsubscribe(secondary);
      xSignalUnsubscribe(primary);
      if (rebind) xEventLoopLeave();
      cleanup.finish();
      lock.lock();
    } else {
      // A waker can drop both the Signal and the last receiver while the
      // owner finishes deregistration. Pin this walk across every unlock.
      keep = registration;
      cleanup.begin();
      queued = registration;
      if (!owner->enqueue(this)) queued = none; // The loop will call cancel().
    }
    wake(lock);
  }

  static void notify(int signo, void *arg) {
    auto *state = static_cast<State *>(arg);
    // A token listener can drop both the Signal and its pending receivers.
    Option<Arc<State>> keep;
    sys::_::Lock       lock(state->gate);
    if (state->closed) return;
    keep          = state->registration;
    state->latest = signo;
    ++state->version;
    lock.unlock();
    state->first.cancel();
    lock.lock();
    state->wake(lock);
  }

  void wake(sys::_::Lock &lock) {
    while (auto *next = waiting.front()) {
      if (!closed && next->seen == version) break;
      {
        auto waker = waiting.wake(*next);
        lock.unlock();
        XPP_IF_SOME(w, waker) {
          w->wake();
        }
      }
      lock.lock();
    }
  }

  const xEventLoop             loop;
  const xpp::_::LoopRef        owner;
  sync::CancellationToken      first;
  sys::_::Mutex                gate;
  sync::_::WaitQueue<Receiver> waiting;
  uint64_t                     version  = 0;
  uint64_t                     consumed = 0;
  int                          latest   = 0;
  bool                         closed   = false;

private:
  xSignalSubscription primary   = nullptr;
  xSignalSubscription secondary = nullptr;
  Option<Arc<State>>  registration, queued;
  xpp::_::TaskCleanup cleanup;
};

struct Receive : xpp::_::PromiseNode<int>, Receiver {
  explicit Receive(const Arc<State> &state) : state(state) {
    sys::_::Lock lock(state->gate);
    seen = state->consumed;
  }

  ~Receive() override {
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    old = state->waiting.cancel(*this);
  }

  Option<int> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    if (state->closed) {
      lock.unlock();
      return cx.cancel();
    }
    if (seen != state->version) {
      old             = state->waiting.wake(*this);
      state->consumed = state->version;
      cx.consume_budget();
      return state->latest;
    }
    old = state->waiting.register_or_update(*this, cx.waker());
    return none;
  }

  Arc<State> state;
};

} // namespace _

/// A move-only subscription. The registering loop drives delivery. Receivers
/// and the cancellation token can be used on other workers.
class Signal {
public:
  Signal(Signal &&) noexcept = default;
  Signal &operator=(Signal &&other) noexcept {
    if (this != &other) {
      close();
      m_state = std::move(other.m_state);
    }
    return *this;
  }
  ~Signal() {
    close();
  }

  /// Wait for a signal number. Concurrent waits observe the same delivery.
  /// At most the latest unconsumed delivery is retained between calls.
  Promise<int> recv() const {
    return xpp::_::make_pending<int, _::Receive>(&m_state->owner, m_state);
  }

  /// A one-shot stop token, cancelled on the first signal.
  sync::CancellationToken token() const {
    return m_state->first;
  }

  /// Cancel pending receives and unsubscribe. Dropping the handle also closes it.
  void close() const {
    if (m_state) m_state->close();
  }

private:
  friend io::Result<Signal> listen(int);
  friend io::Result<Signal> listen_shutdown();

  explicit Signal(Arc<_::State> state) : m_state(std::move(state)) {}

  static io::Result<Signal> open(int first, int second) {
    if (!xpp::_::LoopState::available()) return err(io::Error::from_xerrno(xErrno_InvalidContext));
    auto allocated = Arc<_::State>::try_make(xEventLoopCurrent());
    XPP_IF_OK(state, allocated) {
      auto rc = (*state)->open(*state, first, second);
      if (rc != xErrno_Ok) return err(io::Error::from_xerrno(rc));
      return ok(Signal(std::move(*state)));
    }
    return err(io::Error(io::ErrorKind::OutOfMemory));
  }

  Arc<_::State> m_state;
};

/// Subscribe immediately on the current event loop.
inline io::Result<Signal> listen(int signo) {
  return Signal::open(signo, 0);
}

/// Subscribe to SIGINT and SIGTERM together. Keep the owner through the drain
/// to continue handling repeated signals while requests finish.
inline io::Result<Signal> listen_shutdown() {
  return Signal::open(SIGINT, SIGTERM);
}

/// Register now and resolve once, on SIGINT or SIGTERM. Dropping the promise
/// withdraws both subscriptions. Use listen_shutdown() for detailed setup errors.
inline Promise<void> shutdown() {
  struct Hold {
    Signal subscription;
    void   operator()(int) const {}
  };
  auto result = listen_shutdown();
  XPP_IF_OK(watch, result) {
    auto ready = watch->recv();
    return ready.then(Hold{std::move(*watch)});
  }
  auto failed = xpp::async<void>();
  failed.second.reject(result.unwrap_err().kind() == io::ErrorKind::OutOfMemory
                         ? AsyncError::OutOfMemory
                         : AsyncError::SubmissionFailed);
  return std::move(failed.first);
}

} // namespace signal
} // namespace xpp

#endif // XPP_SIGNAL_H
