/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * driver.h - A pinned task owns each native child through reaping.
 */

#ifndef XPP_PROCESS_DRIVER_H
#define XPP_PROCESS_DRIVER_H

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/io/error.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/scope.h>

#include <x/base/process.h>

namespace xpp {
namespace process {

enum class Stdio {
  Null    = xProcessStdio_Null,
  Inherit = xProcessStdio_Inherit,
  Piped   = xProcessStdio_Piped
};

class ExitStatus {
public:
  explicit ExitStatus(xProcessStatus status) : m_status(status) {}

  bool success() const noexcept {
    return !m_status.error && !m_status.signal && !m_status.code;
  }
  Option<int> code() const noexcept {
    if (m_status.signal) return none;
    return m_status.code;
  }
  Option<int> signal() const noexcept {
    if (!m_status.signal) return none;
    return m_status.signal;
  }

private:
  xProcessStatus m_status;
};

struct Output {
  ExitStatus status;
  Bytes      out;
  Bytes      err;
};

namespace _ {

inline io::Error process_error(xErrno rc) {
  return rc == xErrno_SysError ? io::Error::from_errno(errno) : io::Error::from_xerrno(rc);
}

constexpr size_t pipe_capacity = 16384;

struct Pipe {
  Vec<uint8_t>         data;
  size_t               offset = 0;
  Option<io::Error>    error;
  Option<PromiseWaker> wake;
  void                *waiter  = nullptr;
  bool                 open    = false;
  bool                 closing = false;
  bool                 capture = false;

  void consume(size_t n) {
    offset += n;
    if (offset == data.len()) {
      offset = 0;
      data.clear();
    }
  }
};

// Hold notifications until after releasing the mutex. A wake may immediately
// run the reader on another worker, or release the last reference to it.
struct Notifications {
  Option<PromiseWaker> pipes[3];
  Option<PromiseWaker> driver;

  void send() {
    for (auto &w : pipes)
      if (w) w.unwrap().wake();
    if (driver) driver.unwrap().wake();
  }
};

struct ProcessState : xpp::_::LoopTask {
  ProcessState(const xpp::_::LoopRef &owner, bool discard_output)
      : owner(owner), discard_output(discard_output) {
    cancel = [](xpp::_::LoopTask *entry) {
      // A manually driven EventLoop can be destroyed with live children.
      // No further exit callback can be delivered on this loop.
      auto *state = static_cast<ProcessState *>(entry);
      state->finish(nullptr);
    };
  }

  static void ready(xProcess, xProcessPipe, void *ud) {
    auto &state = *static_cast<ProcessState *>(ud);
    // Only the owning loop changes the driver waker.
    if (state.driver) state.driver.unwrap().wake();
  }

  static void exited(xProcess, const xProcessStatus *status, void *ud) {
    static_cast<ProcessState *>(ud)->finish(status);
  }

  xErrno start(const xProcessConf &conf) {
    auto rc = xProcessSpawn(&conf, &ready, &exited, this, &process);
    if (rc != xErrno_Ok) return rc;
    pid           = xProcessPid(process);
    pipes[0].open = conf.in == xProcessStdio_Piped;
    pipes[1].open = conf.out == xProcessStdio_Piped;
    pipes[2].open = conf.err == xProcessStdio_Piped;
    owner->track(this);
    return xErrno_Ok;
  }

  // No OS operation or callback keeps a pointer into a caller's buffer.
  // Each streaming endpoint admits one block. Captures share one byte limit.
  void close(xProcessPipe index) {
    Notifications notify;
    sys::_::Lock  lock(gate);
    auto         &pipe  = pipes[index];
    pipe.closing        = true;
    notify.pipes[index] = pipe.wake.take();
    if (pipe.open) notify.driver = driver;
    lock.unlock();
    notify.send();
  }

  void end_pipe(xProcessPipe index, Notifications &notify) {
    auto &pipe = pipes[index];
    if (!pipe.open) return;
    xProcessClosePipe(process, index);
    pipe.open           = false;
    notify.pipes[index] = pipe.wake.take();
  }

  void pump_input(Notifications &notify) {
    auto &pipe = pipes[0];
    if (!pipe.open) return;
    if (!pipe.data.empty()) {
      size_t n = 0;
      auto   rc =
        xProcessWrite(process, pipe.data.data() + pipe.offset, pipe.data.len() - pipe.offset, &n);
      if (rc == xErrno_Again) return;
      if (rc != xErrno_Ok || !n) {
        pipe.error = rc == xErrno_Ok ? io::Error(io::ErrorKind::WriteZero) : process_error(rc);
        return end_pipe(xProcessPipe_Stdin, notify);
      }
      pipe.consume(n);
      if (!pipe.data.empty()) {
        notify.driver = driver;
        return;
      }
    }
    if (pipe.closing)
      end_pipe(xProcessPipe_Stdin, notify);
    else
      notify.pipes[0] = pipe.wake.take();
  }

  void pump_output(xProcessPipe index, Notifications &notify, bool draining) {
    auto &pipe = pipes[index];
    if (!pipe.open) return;
    if (pipe.closing || (pipe.capture && capture_error)) return end_pipe(index, notify);
    if (!draining && !pipe.capture && !pipe.data.empty()) return;

    // Give the other pipe and the loop a turn, even for an endless writer.
    // After exit the backend exposes a finite snapshot of the pipe tail.
    uint8_t buffer[pipe_capacity];
    for (unsigned i = 0; draining || i < 4; ++i) {
      size_t n  = 0;
      auto   rc = xProcessRead(process, index, buffer, sizeof(buffer), &n);
      if (rc == xErrno_Again && !draining) return;
      if (rc != xErrno_Ok) {
        pipe.error = process_error(rc);
      } else if (!n) {
        return end_pipe(index, notify);
      } else if (discard_output) {
        // status() has no reader. Drain configured pipes without retaining
        // data or closing the read end while the child is still writing.
        continue;
      } else if (pipe.capture && n > remaining) {
        pipe.error = io::Error(io::ErrorKind::LimitExceeded);
      } else if (!pipe.data.try_extend_from_slice({buffer, n})) {
        pipe.error = io::Error(io::ErrorKind::OutOfMemory);
      }
      if (pipe.error) {
        if (pipe.capture) capture_error = pipe.error;
        return end_pipe(index, notify);
      }
      if (pipe.capture) {
        remaining -= n;
      } else if (!draining) {
        notify.pipes[index] = pipe.wake.take();
        return;
      }
    }
    notify.driver = driver;
  }

  void pump(const PromiseContext &cx) {
    Notifications notify;
    sys::_::Lock  lock(gate);
    if (!driver) driver = cx.waker();
    pump_input(notify);
    pump_output(xProcessPipe_Stdout, notify, false);
    pump_output(xProcessPipe_Stderr, notify, false);
    // A different worker may have found the limit already exceeded when
    // converting buffered readers to capture. Only the owner can stop it.
    if (capture_error) xProcessTerminate(process, 1);
    lock.unlock();
    notify.send();
  }

  void capture(bool out, bool err, size_t limit) {
    Option<PromiseWaker> wake;
    sys::_::Lock         lock(gate);
    remaining = limit;
    for (int i = 1; i <= 2; ++i) {
      if (!(i == 1 ? out : err)) continue;
      auto &pipe   = pipes[i];
      pipe.capture = true;
      if (capture_error) continue;
      if (pipe.error)
        capture_error = pipe.error;
      else if (pipe.data.len() > remaining)
        capture_error = io::Error(io::ErrorKind::LimitExceeded);
      else
        remaining -= pipe.data.len();
    }
    wake = driver;
    lock.unlock();
    if (wake) wake.unwrap().wake();
  }

  io::Result<ExitStatus> status() const {
    if (exit_status.error) return err(io::Error::from_errno(exit_status.error));
    return ok(ExitStatus(exit_status));
  }

  io::Result<Output> output() {
    sys::_::Lock lock(gate);
    if (capture_error) return err(capture_error.unwrap());
    auto result = status();
    if (!result) return err(result.unwrap_err());
    return ok(Output{*result, captured(pipes[1]), captured(pipes[2])});
  }

  static Bytes captured(Pipe &pipe) {
    return pipe.capture ? Bytes::from(std::move(pipe.data)) : Bytes();
  }

  void finish(const xProcessStatus *status) {
    auto          keep = std::move(reaping);
    Notifications notify;
    xListDel(this);
    sys::_::Lock lock(gate);
    if (status) {
      exit_status = *status;
      if (!pipes[0].data.empty() && !pipes[0].error)
        pipes[0].error = io::Error(io::ErrorKind::BrokenPipe);
      pump_output(xProcessPipe_Stdout, notify, true);
      pump_output(xProcessPipe_Stderr, notify, true);
    } else {
      exit_status.error = ECANCELED;
      for (auto &pipe : pipes)
        if (pipe.open) pipe.error = io::Error::from_errno(ECANCELED);
    }
    for (auto &pipe : pipes) {
      pipe.open = false;
      if (pipe.wake) notify.pipes[&pipe - pipes] = pipe.wake.take();
    }
    notify.driver = driver.take();
    auto handle   = process;
    process       = nullptr;
    lock.unlock();
    xProcessDestroy(handle);
    done.cancel();
    notify.send();
    if (keep) {
      cleanup.finish();
      auto runtime = owner->runtime();
      if (runtime) runtime.as_deref()->release_worker_use();
    }
  }

  // The task can be aborted before its first poll. Reserve the acknowledgement
  // while the driver still has a task context and a live worker, then return
  // to the loop. The native exit callback releases both reservations.
  void abort(const Arc<ProcessState> &self) {
    if (!process) return;
    cleanup.begin();
    reaping      = self;
    auto runtime = owner->runtime();
    if (runtime) runtime.as_deref()->worker_uses.fetch_add(1, std::memory_order_relaxed);
    xProcessTerminate(process, 1);
  }

  const xpp::_::LoopRef   owner;
  sys::_::Mutex           gate;
  Pipe                    pipes[3];
  Option<PromiseWaker>    driver;
  Option<io::Error>       capture_error;
  size_t                  remaining = 0;
  sync::CancellationToken done;
  xProcessStatus          exit_status{};
  int                     pid = -1;
  const bool              discard_output;

  // Owner-loop only.
  xProcess                  process = nullptr;
  Option<Arc<ProcessState>> reaping;
  xpp::_::TaskCleanup       cleanup;
};

struct Driver : xpp::_::PromiseNode<void> {
  explicit Driver(const Arc<ProcessState> &state) : state(state) {}
  ~Driver() override {
    state->abort(state);
  }

  Option<Void> poll(const PromiseContext &cx) override {
    if (!state->process) return Void{};
    if (!stopping) {
      if (!cancel) cancel = xpp::_::_extract_node(task::cancelled());
      if (cancel->poll(cx)) {
        stopping = true;
        xProcessTerminate(state->process, 0);
      }
    }
    state->pump(cx);
    return none;
  }

  Arc<ProcessState>            state;
  xpp::_::OwnPromiseNode<void> cancel;
  bool                         stopping = false;
};

} // namespace _
} // namespace process
} // namespace xpp

#endif // XPP_PROCESS_DRIVER_H
