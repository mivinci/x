/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * test/runtime.h - Drive a local runtime from a synchronous test.
 */

#ifndef XPP_TEST_RUNTIME_H
#define XPP_TEST_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/panic.h>
#include <xpp/runtime/core.h>

namespace xpp {
namespace test {

enum class Clock {
  Paused,
  Real
};

/// Binds its loop on the creating thread until shutdown or destruction.
/// The default paused clock skips idle time to the next timer. Select Real
/// for blocking tests that race timers against external producers or I/O.
/// Drive nested runtimes in stack order.
class Runtime final : private xpp::Runtime {
public:
  Runtime() : Runtime(Clock::Paused) {}

  explicit Runtime(const tracing::Subscriber &subscriber) : Runtime(Clock::Paused, subscriber) {}

  explicit Runtime(Clock clock, const tracing::Subscriber &subscriber = tracing::Subscriber())
      : xpp::Runtime(clock == Clock::Paused ? EventLoop(xEventLoopCreatePaused()) : EventLoop{},
                     subscriber),
        m_binding(m_loop.unwrap()) {}

  using xpp::Runtime::executor;
  using xpp::Runtime::executors;
  using xpp::Runtime::spawn;
  using xpp::Runtime::spawn_blocking;

  template <class Func, class... Args>
  _::TaskResult<Func, Args...> block_on(Func &&fn, Args &&...args) {
    check_current();
    return xpp::Runtime::block_on(std::forward<Func>(fn), std::forward<Args>(args)...);
  }

  /// The paused clock starts at zero. Real time uses the monotonic clock.
  /// Reading either clock is safe from any thread.
  uint64_t now_ns() const noexcept {
    return m_state->clock.now();
  }

  uint64_t now_ms() const noexcept {
    return now_ns() / 1000000;
  }

  /// Drain runnable work and due timers without waiting for future events.
  void run_until_idle(size_t max_turns = 100000) {
    drive(now_ns(), max_turns);
  }

  /// Visit each deadline in order, including timers armed by continuations.
  void advance(uint64_t ms, size_t max_turns = 100000) {
    drive(_::deadline_after(now_ns(), ms), max_turns);
  }

  /// Model time spent inside a callback or a stalled loop. Dispatch resumes
  /// on the next turn, so a queued task can expire before its first poll.
  void elapse(uint64_t ms) {
    elapse_ns(_::deadline_after(0, ms));
  }

  void elapse_ns(uint64_t ns) {
    check_paused();
    xTestClockAdvanceNs(m_state->clock.handle, ns);
  }

  void shutdown(uint64_t grace_ms = 0) {
    if (!m_loop) return;
    check_current();
    _::AwaitGuard::check_block_on();
    m_binding.leave();
    xpp::Runtime::shutdown(grace_ms);
  }

private:
  void check_current() const {
    if (m_executors[0].is_current()) return;
    if (m_executors[0].is_closed()) XPP_THROW(ExecutorClosed(), "xpp executor closed");
    XPP_THROW_AS(std::logic_error, "test runtime requires its current owner loop");
  }

  void check_paused() const {
    check_current();
    if (!m_state->clock.handle)
      XPP_THROW_AS(std::logic_error, "manual time control requires a paused test clock");
  }

  void drive(uint64_t target_ns, size_t max_turns) {
    check_paused();
    _::AwaitGuard::check_block_on();
    tracing::_::RuntimeDefault runtime_default(default_subscriber());
    auto                       loop = m_loop.unwrap().handle();
    for (size_t turn = 0; turn < max_turns; ++turn) {
      if (!_::LoopDispatch::step_until(loop, target_ns)) return;
    }
    XPP_THROW_AS(std::runtime_error, "test runtime exceeded its event loop turn limit");
  }

  WaitScope m_binding;
};

} // namespace test
} // namespace xpp

#endif // XPP_TEST_RUNTIME_H
