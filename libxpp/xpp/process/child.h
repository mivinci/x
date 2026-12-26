/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * child.h - Transferable child control and asynchronous pipe endpoints.
 */

#ifndef XPP_PROCESS_CHILD_H
#define XPP_PROCESS_CHILD_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <xpp/panic.h>
#include <xpp/process/driver.h>

namespace xpp {
namespace process {

class Child;
class Command;

/// Bound the combined stdout and stderr captured by a single operation.
constexpr size_t default_output_limit = 16 * 1024 * 1024;

namespace _ {

// A pipe call only touches the application buffer inside its own poll. The
// registration belongs to the operation until a transfer or cancellation,
// even between the readiness notification and the next poll.
struct Transfer : xpp::_::PromiseNode<io::Result<size_t>> {
  Transfer(Arc<ProcessState> state, xProcessPipe index, void *dst, const void *src, size_t len)
      : state(std::move(state)), index(index), dst(dst), src(src), len(len) {}

  ~Transfer() override {
    if (!registered) return;
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    auto                &pipe = state->pipes[index];
    if (pipe.waiter == this) {
      pipe.waiter = nullptr;
      old         = pipe.wake.take();
    }
  }

  Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
    using Result = io::Result<size_t>;
    Option<PromiseWaker> old, driver;
    sys::_::Lock         lock(state->gate);
    auto                &pipe = state->pipes[index];
    if (pipe.waiter && pipe.waiter != this)
      XPP_THROW_AS(std::logic_error, "another child pipe transfer is pending");
    if (registered) {
      pipe.waiter = nullptr;
      old         = pipe.wake.take();
      registered  = false;
    }
    if (pipe.closing) return Result(err, io::Error(io::ErrorKind::BadDescriptor));
    if (dst && !pipe.data.empty()) {
      auto n = std::min(len, pipe.data.len() - pipe.offset);
      std::memcpy(dst, pipe.data.data() + pipe.offset, n);
      pipe.consume(n);
      if (pipe.data.empty() && pipe.open) driver = state->driver;
      lock.unlock();
      if (driver) driver.unwrap().wake();
      return Result(ok, n);
    }
    if (pipe.error) return Result(err, pipe.error.unwrap());
    if (!len && pipe.data.empty()) return Result(ok, 0);
    if (!pipe.open) {
      if (src) return Result(err, io::Error(io::ErrorKind::BrokenPipe));
      return Result(ok, 0);
    }
    if (src && pipe.data.empty()) {
      auto n = std::min(len, pipe_capacity);
      if (!pipe.data.try_extend_from_slice({static_cast<const uint8_t *>(src), n}))
        return Result(err, io::Error(io::ErrorKind::OutOfMemory));
      driver = state->driver;
      lock.unlock();
      if (driver) driver.unwrap().wake();
      return Result(ok, n);
    }
    pipe.wake   = cx.waker();
    pipe.waiter = this;
    registered  = true;
    return none;
  }

  Arc<ProcessState> state;
  xProcessPipe      index;
  void             *dst;
  const void       *src;
  size_t            len;
  bool              registered = false;
};

class Endpoint {
public:
  Endpoint(Endpoint &&) noexcept = default;
  Endpoint &operator=(Endpoint &&other) noexcept {
    if (this != &other) {
      close();
      m_state = std::move(other.m_state);
      m_index = other.m_index;
    }
    return *this;
  }
  ~Endpoint() {
    close();
  }

  /// Closing the writing end delivers EOF after previously accepted bytes.
  void close() noexcept {
    if (m_state) m_state.take()->close(m_index);
  }

protected:
  Endpoint(const Arc<ProcessState> &state, xProcessPipe index) : m_state(state), m_index(index) {}

  Promise<io::Result<size_t>> transfer(void *dst, const void *src, size_t len) {
    if (!len) return resolve(io::Result<size_t>(ok, 0));
    if (!dst && !src)
      return resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::InvalidInput)));
    return operation(dst, src, len);
  }

  // A zero-length operation here waits for the input buffer to drain.
  Promise<io::Result<size_t>> operation(void *dst, const void *src, size_t len) {
    if (!m_state) return resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::BadDescriptor)));
    auto state = m_state;
    return xpp::_::make_pending<io::Result<size_t>, Transfer>(nullptr, state.take(), m_index, dst,
                                                              src, len);
  }

private:
  friend class xpp::process::Child;
  void release_to_capture() {
    m_state = none;
  }

  Option<Arc<ProcessState>> m_state;
  xProcessPipe              m_index;
};

} // namespace _

class ChildStdin final : public _::Endpoint {
public:
  Promise<io::Result<size_t>> write(const void *data, size_t len) {
    return transfer(nullptr, data, len);
  }

  /// Wait for accepted bytes to reach the OS pipe, including late write errors.
  Promise<io::Result<void>> flush() {
    return operation(nullptr, nullptr, 0).map_ok([](size_t) {});
  }

private:
  friend class Child;
  using Endpoint::Endpoint;
};

/// Both stdout and stderr implement the same asynchronous reader interface.
class ChildReader final : public _::Endpoint {
public:
  Promise<io::Result<size_t>> read(void *data, size_t len) {
    return transfer(data, nullptr, len);
  }

private:
  friend class Child;
  using Endpoint::Endpoint;
};

/// Dropping the handle closes its remaining pipe ends. The scope still
/// owns the process. A wait may be dropped, retried or shared by many tasks.
class Child {
public:
  Child(Child &&) noexcept            = default;
  Child &operator=(Child &&) noexcept = default;

  int id() const noexcept {
    return m_state ? m_state.as_deref()->pid : -1;
  }

  Promise<io::Result<ExitStatus>> wait() const {
    auto state = checked_state();
    return state->done.cancelled().then([state] { return state->status(); });
  }

  /// Close any retained stdin and collect the two unclaimed readers
  /// concurrently. The process and its capture outlive the returned wait.
  Promise<io::Result<Output>> wait_with_output(size_t limit = default_output_limit) {
    auto state = checked_state();
    if (m_collected) XPP_THROW_AS(std::logic_error, "child output already claimed");
    m_collected = true;
    m_input     = none;
    state->capture(m_out.is_some(), m_err.is_some(), limit);
    if (m_out) m_out.take().unwrap().release_to_capture();
    if (m_err) m_err.take().unwrap().release_to_capture();
    return state->done.cancelled().then([state] { return state->output(); });
  }

  Option<ChildStdin> take_stdin() {
    return m_input.take();
  }
  Option<ChildReader> take_stdout() {
    return m_out.take();
  }
  Option<ChildReader> take_stderr() {
    return m_err.take();
  }

  void cancel() const {
    m_driver.cancel();
  }
  void abort() const {
    m_driver.abort();
  }

  void detach() noexcept {
    m_input = none;
    m_out   = none;
    m_err   = none;
    m_state = none;
    m_driver.detach();
  }

private:
  friend class Command;
  Child(const Arc<_::ProcessState> &state, task::JoinHandle<void> driver)
      : m_state(state), m_driver(std::move(driver)) {
    if (state->pipes[0].open) m_input = ChildStdin(state, xProcessPipe_Stdin);
    if (state->discard_output) return;
    if (state->pipes[1].open) m_out = ChildReader(state, xProcessPipe_Stdout);
    if (state->pipes[2].open) m_err = ChildReader(state, xProcessPipe_Stderr);
  }

  Arc<_::ProcessState> checked_state() const {
    if (!m_state) XPP_THROW_AS(std::logic_error, "wait on empty child handle");
    auto state = m_state;
    return state.take();
  }

  Option<Arc<_::ProcessState>> m_state;
  task::JoinHandle<void>       m_driver;
  Option<ChildStdin>           m_input;
  Option<ChildReader>          m_out;
  Option<ChildReader>          m_err;
  bool                         m_collected = false;
};

} // namespace process
} // namespace xpp

#endif // XPP_PROCESS_CHILD_H
