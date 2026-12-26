/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * timer.h - xpp::Timer: callback-style timer with pause/resume.
 *
 * Supports both one-shot (repeat_ms == 0) and repeating
 * (repeat_ms > 0) timers via a callback API. Complements
 * xpp::after(ms) which is Promise-based and one-shot only.
 *
 * Must be constructed within a WaitScope. The callback runs on the
 * WaitScope thread. Move-only; RAII destructor stops the timer.
 *
 * Each xTimerStartManaged registration retains the callback state
 * through expiry, explicit stop or loop destruction.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_TIMER_H
#define XPP_TIMER_H

#include <atomic>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/promise/allocator.h>
#include <xpp/result.h>

#include <x/base/event.h>

namespace xpp {

namespace _ {

// A successful submission hands the argument to fire/cancel. On failure
// return ownership to the caller so it can settle a pending resolver.
template <class T>
Result<xTimer, Own<T>> start_managed_timer(xTimerFunc fire, Own<T> arg, xTimerFunc cancel,
                                           uint64_t timeout_ms, uint64_t repeat_ms) {
  auto id = xTimerStartManaged(fire, arg.get(), cancel, timeout_ms, repeat_ms);
  if (!id) return err(std::move(arg));
  arg.release();
  return ok(id);
}

} // namespace _

/**
 * @brief Callback-style timer with pause/resume.
 *
 * Wraps `xTimerStartManaged` / `xTimerStop` in a move-only RAII class.
 * Supports both one-shot (`repeat_ms == 0`) and repeating
 * (`repeat_ms > 0`) timers.
 *
 * @par Construction
 * Two overloads:
 * - `Timer(ms, cb)` — symmetric repeating (timeout = repeat = ms)
 * - `Timer(timeout_ms, repeat_ms, cb)` — explicit; `repeat_ms == 0`
 *   for one-shot
 *
 * @par WaitScope contract
 * Must be constructed within a WaitScope. The callback runs on the
 * WaitScope thread. `start()` after `stop()` also requires a live
 * WaitScope on the current thread.
 *
 * @par Pause / resume
 * `stop()` cancels the current timer but keeps `timeout_ms` and
 * `repeat_ms` so `start()` can reschedule. `start()` does NOT
 * preserve the original deadline — the next fire is `timeout_ms`
 * away, matching libuv's `uv_timer_stop` / `uv_timer_start` semantics.
 *
 * @par Callback exceptions
 * Callbacks must handle their own exceptions by default. With XPP_HAS_EXCEPTIONS,
 * an escaping exception stops this registration. A C++ run or blocking wait
 * rethrows it after dispatch. A runtime worker or raw C run logs it.
 *
 * @par Self-stop from callback
 * Calling `stop()` from inside the callback is safe and supported.
 * libx re-arms repeating timers before invoking the callback, so
 * `xTimerStop` will find a valid timer in the heap and remove it.
 *
 * @par Loop-destroy cleanup
 * When the host event loop is destroyed with the timer still
 * pending, libx invokes the `on_cancel` hook, which nulls the
 * stored handle. The destructor then sees a null handle and skips
 * `xTimerStop`. The user callback is NOT invoked on this path.
 *
 * @par Comparison with xpp::after(ms)
 * - `after(ms)` is Promise-based, one-shot, integrates with `.then()`
 * - `Timer` is callback-based, supports repeating, integrates with
 *   nothing (just fires the callback)
 *
 * Use `after(ms)` when you need Promise composition. Use `Timer`
 * when you need a periodic callback or a simple one-shot callback
 * without Promise overhead.
 */
class Timer {
public:
  /// @brief Symmetric repeating: fires every @p ms milliseconds.
  ///
  /// Equivalent to `Timer(ms, ms, cb)`.
  template <class F> Timer(uint64_t ms, F &&cb) : Timer(ms, ms, std::forward<F>(cb)) {}

  /// @brief Explicit construction with separate timeout and repeat.
  ///
  /// @param timeout_ms  Delay before the first fire.
  /// @param repeat_ms   Interval for subsequent fires. 0 = one-shot.
  /// @param cb          Callback invoked on each fire.
  template <class F>
  Timer(uint64_t timeout_ms, uint64_t repeat_ms, F &&cb)
      : m_state(Arc<State>::make(timeout_ms, repeat_ms, std::forward<F>(cb))) {
    start();
  }

  ~Timer() {
    stop();
  }

  Timer(Timer &&) noexcept = default;
  Timer &operator=(Timer &&o) noexcept {
    if (this != &o) {
      stop(); // release current timer before overwriting m_state
      m_state = std::move(o.m_state);
    }
    return *this;
  }
  Timer(const Timer &)            = delete;
  Timer &operator=(const Timer &) = delete;

  /// @brief Stop the timer. Idempotent.
  ///
  /// The owner removes the timer synchronously. A remote stop invalidates
  /// this registration and queues removal. An already running callback
  /// can still finish. Serialize start, move and destruction of the Timer.
  void stop() {
    if (!m_state) return;
    auto active = m_state->handle.exchange(nullptr);
    if (active) xTimerStop(active);
  }

  /// @brief Resume the timer after `stop()`.
  ///
  /// Schedules a new `xTimerStartManaged` with the original parameters.
  /// Returns `false` if the timer is already active or no live event
  /// loop is registered on the current thread.
  ///
  /// Does NOT preserve the original deadline — the next fire is
  /// `timeout_ms` away.
  bool start() {
    if (!m_state || is_active()) return false;
    auto *reg = new (std::nothrow) Registration{m_state, nullptr};
    if (!reg) return false;
    auto  result = _::start_managed_timer(&fire, Own<Registration>(reg), &cancel,
                                          m_state->timeout_ms, m_state->repeat_ms);
    if (result.is_err()) return false;
    reg->id = result.unwrap();
    m_state->handle.store(reg->id);
    return true;
  }

  /// @brief True if the timer is currently scheduled (has a non-null handle).
  bool is_active() const noexcept {
    return handle() != nullptr;
  }

  /// @brief Equivalent to `is_active()`.
  explicit operator bool() const noexcept {
    return is_active();
  }

  /// @brief Underlying `xTimer` handle for C API interop, or nullptr.
  xTimer handle() const noexcept {
    return m_state ? m_state->handle.load() : nullptr;
  }

private:
  struct Callback {
    virtual void invoke() = 0;
    virtual ~Callback()   = default;
  };

  template <class F> struct CallbackImpl final : Callback {
    explicit CallbackImpl(F &&fn) : f(std::forward<F>(fn)) {}
    void invoke() override {
      f();
    }
    typename std::decay<F>::type f;
  };

  // Arc embeds a concrete State. The node allocator preserves the callback's
  // original allocation and alignment even for over-aligned captures in C++11.
  struct State {
    template <class F>
    State(uint64_t timeout, uint64_t repeat, F &&cb)
        : timeout_ms(timeout), repeat_ms(repeat),
          callback(_::promise::allocate<CallbackImpl<F>>(nullptr, std::forward<F>(cb))) {}

    uint64_t                               timeout_ms;
    uint64_t                               repeat_ms;
    std::atomic<xTimer>                    handle{nullptr};
    Own<Callback, _::PromiseNodeAllocator> callback;
  };

  // Each arming owns a separate reference. A deferred stop can outlive
  // the Timer and must never clear a subsequently restarted timer.
  struct Registration {
    Arc<State> state;
    xTimer     id;
  };

  Arc<State> m_state;

  static void fire(void *arg) {
    auto *reg   = static_cast<Registration *>(arg);
    auto  state = reg->state;
    auto  id    = reg->id;
    if (state->repeat_ms == 0) {
      Own<Registration> completed(reg);
      if (!state->handle.compare_exchange_strong(id, nullptr)) return;
    } else if (state->handle.load() != id) {
      xTimerStop(id);
      return;
    }
    // Keep the callable alive if it destroys or restarts its Timer.
    XPP_TRY {
      state->callback->invoke();
    }
    XPP_CATCH(...) {
      if (state->repeat_ms && state->handle.compare_exchange_strong(id, nullptr)) xTimerStop(id);
      _::LoopDispatch::callback_failed();
    }
  }

  static void cancel(void *arg) {
    Own<Registration> reg(static_cast<Registration *>(arg));
    reg->state->handle.compare_exchange_strong(reg->id, nullptr);
  }
};

} // namespace xpp

#endif // XPP_TIMER_H
