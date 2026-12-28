/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event.h - C++ RAII wrapper for xEventLoop.
 *
 * EventLoop owns the handle (create/destroy). WaitScope manages the
 * thread-local binding (enter/leave). Separation matches libx's C API
 * where xEventLoopEnter/Leave are independent of create/destroy.
 *
 * Usage:
 *   xpp::EventLoop loop;
 *   {
 *     xpp::WaitScope scope(loop);
 *     xTimerStart(my_cb, loop.handle(), nullptr, 100, 0);
 *     loop.run();           // until stopped or out of work
 *   }                       // WaitScope leaves the loop
 */

#ifndef XPP_EVENT_H
#define XPP_EVENT_H

#include <cstdint>

#include <xpp/handle.h>
#include <xpp/promise/error.h>

#include <x/base/event.h>
#include <x/base/log.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {

namespace test {
class Runtime;
}

namespace _ {

// Keep C++ callback exceptions out of the C dispatcher. Each nested run
// owns its exception until the backend has finished cleaning up the batch.
class LoopDispatch {
public:
#if X_SIMULATION
  static bool step(xSim sim, uint64_t target_ns) {
#if XPP_HAS_EXCEPTIONS
    LoopDispatch dispatch(nullptr);
    bool         progress = xSimStep(sim, target_ns);
    if (dispatch.m_failure) std::rethrow_exception(dispatch.m_failure);
    return progress;
#else
    return xSimStep(sim, target_ns);
#endif
  }
#endif
#if XPP_HAS_EXCEPTIONS
  static void run(xEventLoop loop, int mode) {
    LoopDispatch dispatch(mode == X_RUN_DEFAULT ? loop : nullptr);
    xEventLoopRun(loop, mode);
    if (dispatch.m_failure) std::rethrow_exception(dispatch.m_failure);
  }

  static bool step_until(xEventLoop loop, uint64_t target_ns) {
    LoopDispatch dispatch(nullptr);
    bool         more = xEventLoopStepUntil(loop, target_ns);
    if (dispatch.m_failure) std::rethrow_exception(dispatch.m_failure);
    return more;
  }

  static void callback_failed() {
    auto *dispatch = current();
    if (dispatch && !dispatch->m_failure) {
      dispatch->m_failure = std::current_exception();
      if (dispatch->m_run_until_stopped) xEventLoopStop(dispatch->m_run_until_stopped);
      return;
    }
    // A raw C run or runtime worker has no synchronous C++ caller.
    log_exception("callback", std::current_exception());
  }

  static void log_exception(const char *source, const std::exception_ptr &failure) {
    try {
      std::rethrow_exception(failure);
    } catch (const std::exception &error) {
      xLog(false, "Unhandled xpp %s exception: %s", source, error.what());
    } catch (...) {
      xLog(false, "Unhandled xpp %s exception", source);
    }
  }

private:
  static LoopDispatch *&current() {
    static thread_local LoopDispatch *active = nullptr;
    return active;
  }

  explicit LoopDispatch(xEventLoop loop) : m_previous(current()), m_run_until_stopped(loop) {
    current() = this;
  }
  ~LoopDispatch() {
    current() = m_previous;
  }

  LoopDispatch      *m_previous;
  xEventLoop         m_run_until_stopped;
  std::exception_ptr m_failure;
#else
  static void run(xEventLoop loop, int mode) {
    xEventLoopRun(loop, mode);
  }

  static bool step_until(xEventLoop loop, uint64_t target_ns) {
    return xEventLoopStepUntil(loop, target_ns);
  }

  static void callback_failed() {
    XPP_PANIC("unexpected exception in an event loop callback");
  }

  static void log_exception(const char *source, const Failure &failure) {
    xLog(false, "Unhandled xpp %s failure: %s", source, failure.message);
  }
#endif
};

} // namespace _

/// Run mode for EventLoop::run().
enum class RunMode {
  Default = X_RUN_DEFAULT, ///< Block until stop() or no more active handles.
  Once    = X_RUN_ONCE,    ///< Single iteration, block until the next timer (not if none).
  NoWait  = X_RUN_NOWAIT,  ///< Single iteration, non-blocking poll.
  Wait    = X_RUN_WAIT,    ///< Single iteration, block until an event or wake (even if idle).
};

/**
 * @brief RAII wrapper for xEventLoop handle (create/destroy only).
 *
 * Move-only: copy constructor and copy assignment are deleted. Move
 * constructor and move assignment are defaulted — ownership transfers
 * to the destination, leaving the source in an empty (falsy) state.
 * The moved-from object is safe to destroy or reassign.
 *
 * This class does NOT call xEventLoopEnter/Leave — thread-local
 * binding is managed by WaitScope. This separation mirrors the C API
 * where xEventLoopCreate/Destroy and xEventLoopEnter/Leave are
 * independent operations.
 *
 * Thread safety: the handle itself may be passed to thread-safe APIs
 * (stop, wake, Post) from any thread. Non-thread-safe APIs (run,
 * xTimerStart, xEventAdd) must be called from the thread that entered
 * the loop via WaitScope.
 */
class EventLoop {
public:
  /// Create an event loop. Check `operator bool` for failure.
  EventLoop() : m_loop(xEventLoopCreate()) {}

  /// Destroy the loop (does not Leave — use WaitScope for that).
  ~EventLoop() = default;

  EventLoop(const EventLoop &)                = delete;
  EventLoop &operator=(const EventLoop &)     = delete;
  EventLoop(EventLoop &&) noexcept            = default;
  EventLoop &operator=(EventLoop &&) noexcept = default;

  /// Run the event loop (blocks until stop or no more handles).
  void run(RunMode mode = RunMode::Default) {
    _::LoopDispatch::run(handle(), static_cast<int>(mode));
  }

  /// Stop a running event loop (thread-safe).
  void stop() {
    xEventLoopStop(handle());
  }

  /// Notify the current or next poll. Concurrent wakes may coalesce.
  void wake() {
    xEventLoopWake(handle());
  }

  /// Access the underlying xEventLoop handle for interop with C API.
  xEventLoop handle() const {
    return static_cast<xEventLoop>(m_loop.get());
  }

  /// True if the event loop was created successfully.
  explicit operator bool() const {
    return static_cast<bool>(m_loop);
  }

  /// Return the event loop bound to the current thread via WaitScope.
  /// Panics if called outside a WaitScope.
  static xEventLoop current() {
    xEventLoop loop = xEventLoopCurrent();
    XPP_ASSERT(loop != nullptr, "EventLoop::current() called outside WaitScope");
    return loop;
  }

private:
  friend class test::Runtime;
  explicit EventLoop(xEventLoop loop) : m_loop(loop) {}

  /// Allocator: calls xEventLoopDestroy on deallocate.
  /// (allocate is never called — handles come from xEventLoopCreate.)
  struct Destroy {
    void deallocate(void *p, xpp::Layout) const noexcept {
      xEventLoopDestroy(static_cast<xEventLoop>(p));
    }
  };

  OwnedHandle<Destroy> m_loop;
};

/**
 * @brief RAII scope for xEventLoopEnter / xEventLoopLeave.
 *
 * Non-copyable, non-movable: the enter/leave pair is tied to the
 * scope in which it was created. Moving would leave the original
 * scope without a corresponding Leave, violating the thread-local
 * binding contract.
 *
 * Must be created on the same thread that calls EventLoop::run().
 * The loop is entered on construction and left on destruction.
 *
 * Usage:
 *   xpp::EventLoop loop;
 *   {
 *     xpp::WaitScope scope(loop);
 *     loop.run();
 *   }
 */
class WaitScope {
public:
  explicit WaitScope(const EventLoop &loop) : m_loop(loop.handle()) {
    if (m_loop) {
      xEventLoopEnter(m_loop);
    }
  }

  ~WaitScope() {
    leave();
  }

  WaitScope(const WaitScope &)            = delete;
  WaitScope &operator=(const WaitScope &) = delete;
  WaitScope(WaitScope &&)                 = delete;
  WaitScope &operator=(WaitScope &&)      = delete;

private:
  friend class test::Runtime;
  void leave() {
    if (!m_loop) return;
    xEventLoopLeave();
    m_loop = nullptr;
  }

  xEventLoop m_loop;
};

} // namespace xpp

#endif // XPP_EVENT_H
