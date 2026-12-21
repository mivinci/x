/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * async_fd_adapter.h - Owner-loop registration shared by AsyncFd and its I/O.
 */
#ifndef XPP_IO_ASYNC_FD_ADAPTER_H
#define XPP_IO_ASYNC_FD_ADAPTER_H

#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/handle.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>

#include <x/base/socket.h>

namespace xpp {
namespace io {
namespace _ {

template <class T> Promise<Result<T>> fd_logic_error(const char *message) {
  auto pair = xpp::async<Result<T>>();
  pair.second.reject(std::make_exception_ptr(std::logic_error(message)));
  return std::move(pair.first);
}

// Shared registration owned by an Arc. The callback argument stays valid
// across moves of the public wrapper, and pending operations keep the
// registration alive while observing close before any retry.
struct AsyncFdState final : xpp::_::LoopTask {
  struct SocketCloser {
    void (*close)(void *);

    void deallocate(void *resource, Layout) const noexcept {
      close(resource);
    }
  };
  using SocketOwner = OwnedHandle<SocketCloser>;

  AsyncFdState(int descriptor, bool own, xSocket existing = nullptr, SocketOwner owner = {})
      : fd(descriptor), owns_fd(own), socket(existing), socket_owner(std::move(owner)) {
    cancel       = [](LoopTask *task) { static_cast<AsyncFdState *>(task)->close(true); };
    auto current = xEventLoopCurrent();
    if (fd < 0 || !current) return;
    const auto &scheduler = xpp::_::LoopState::get(current);
    if (scheduler->stopping()) {
      registration_error = xErrno_Cancelled;
      return;
    }

    // Register one edge-triggered source with an idle mask of 0. TCP already
    // has an xSocket registered with the backend; registering the same
    // descriptor twice fails on epoll and replaces kqueue filters, so reuse it.
    if (socket) {
      registration_error = xSocketSetMask(socket, 0);
      if (registration_error != xErrno_Ok) return;
      registration_error = xSocketSetCallback(
        socket,
        [](xSocket, xEventMask mask, void *arg) { static_cast<AsyncFdState *>(arg)->notify(mask); },
        this);
      if (registration_error != xErrno_Ok) return;
    } else {
      source = xEventAdd(
        fd, 0,
        [](int, xEventMask mask, void *arg) { static_cast<AsyncFdState *>(arg)->notify(mask); },
        this);
      registration_error = source ? xErrno_Ok : xErrno_SysError;
      if (!source) return;
    }
    loop = current;
    scheduler->track(this);
  }

  struct Slot {
    PromiseResolver<Result<void>> ready;
    // A direct read or write owns its slot from notification through retry.
    // The promise can be discarded from another thread, so active is atomic.
    std::atomic<bool> active{false};
    bool              busy() const {
      return active.load(std::memory_order_acquire) || ready.is_pending();
    }
  };

  Slot &slot(xEventMask direction) {
    return direction == xEvent_Read ? reader : writer;
  }

  bool is_current_loop() const {
    return thread == std::this_thread::get_id() && loop == xEventLoopCurrent();
  }

  bool can_retry(const PromiseContext &cx) const {
    if (thread != std::this_thread::get_id())
      throw std::logic_error("descriptor operation requires its owning thread");
    return fd < 0 || cx.require_loop(loop);
  }

  // An unset Promise means that the caller can use this direction.
  template <class T> Promise<Result<T>> check(xEventMask direction) {
    if (registration_error != xErrno_Ok)
      return xpp::resolve(Result<T>(err, Error::from_xerrno(registration_error)));
    if (!is_current_loop()) return fd_logic_error<T>("AsyncFd requires its owning event loop");
    if (slot(direction).busy())
      return fd_logic_error<T>("AsyncFd already has a waiter in this direction");
    return {};
  }

  // One readiness waiter per direction. A duplicate returns a rejected
  // Promise without replacing the pending resolver.
  Promise<Result<void>> wait(xEventMask direction) {
    if (fd < 0) return xpp::resolve(Result<void>(ok));
    auto error = check<void>(direction);
    if (error) return error;
    return arm(direction);
  }

  // Store the resolver only after the backend accepts the rearmed mask.
  Promise<Result<void>> arm(xEventMask direction) {
    // A dropped promise expires its weak resolver. Rearm on the next wait,
    // including on poll backends that suspend a delivered interest.
    auto pair = xpp::_::manual_promise<Result<void>>(&xpp::_::LoopState::get(loop));
    auto rc   = set_mask(interests | direction);
    if (rc != xErrno_Ok) {
      pair.second.resolve(Result<void>(err, Error::from_xerrno(rc)));
    } else {
      slot(direction).ready = std::move(pair.second);
    }
    return std::move(pair.first);
  }

  void close(bool shutdown = false) {
    if (fd < 0) return;
    cancelled = shutdown;
    // Invalidate fd before settling so a retry sees the closed state rather
    // than a descriptor number that may already have been reused. Explicit
    // close resolves waits; loop shutdown cancels them. Only own == true
    // closes the raw fd; an adopted socket is released through socket_owner.
    const bool rebind = loop && loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    if (loop) xListDel(this);
    if (source) xEventDel(source);
    if (socket)
      socket_owner.reset();
    else if (owns_fd && fd >= 0)
      ::close(fd);
    if (rebind) xEventLoopLeave();
    loop = nullptr;
    fd   = -1;
    if (shutdown) {
      auto error = std::make_exception_ptr(TaskCancelled());
      reader.ready.reject(error);
      writer.ready.reject(error);
    } else {
      reader.ready.resolve(Result<void>(ok));
      writer.ready.resolve(Result<void>(ok));
    }
  }

  int    fd;
  xErrno registration_error = xErrno_InvalidContext;
  bool   cancelled          = false;
  void  *resource() const {
    return socket_owner.get();
  }

private:
  xErrno set_mask(xEventMask mask) {
    auto result = socket ? xSocketSetMask(socket, mask) : xEventMod(source, mask);
    if (result == xErrno_Ok) interests = mask;
    return result;
  }

  void notify(xEventMask mask) {
    // Only watch directions with an outstanding operation. An idle writable
    // socket must not keep a level-triggered loop busy. Clear the delivered
    // direction before waking its waiter so a retry re-arms explicitly.
    mask &= interests;
    if (!mask) return;
    auto rc = set_mask(interests & ~mask);
    if (rc != xErrno_Ok) {
      auto error = Error::from_xerrno(rc);
      reader.ready.resolve(Result<void>(err, error));
      writer.ready.resolve(Result<void>(err, error));
      return;
    }
    if (mask & xEvent_Read) reader.ready.resolve(Result<void>(ok));
    if (mask & xEvent_Write) writer.ready.resolve(Result<void>(ok));
  }

  bool                  owns_fd;
  const std::thread::id thread = std::this_thread::get_id();
  xSocket               socket;
  SocketOwner           socket_owner;
  xEventLoop            loop      = nullptr;
  xEventSource          source    = nullptr;
  xEventMask            interests = 0;
  Slot                  reader;
  Slot                  writer;
};

// Capture errno at the syscall, before allocating a promise or arming a wait.
inline Result<size_t> fd_result(ssize_t n) {
  if (n < 0) return err(Error::from_errno(errno));
  return ok(static_cast<size_t>(n));
}

// Readiness is a hint. A syscall can still return EAGAIN after a notification.
// The operation keeps its direction slot until completion or drop and holds
// the shared registration so close() is observed before retrying a borrowed
// descriptor. A failed retry re-arms while the slot stays owned.
template <class T, class Func> struct FdOperation final : xpp::_::PromiseNode<Result<T>> {
  FdOperation(const Arc<AsyncFdState> &owner, xEventMask direction, Func fn)
      : owner(owner), direction(direction), fn(std::move(fn)),
        waiting(xpp::_::_extract_node(owner->arm(direction))) {
    owner->slot(direction).active.store(true, std::memory_order_release);
  }

  ~FdOperation() {
    release();
  }

  static Option<Result<T>> attempt(int fd, Func &fn) {
    for (;;) {
      auto result = fn(fd);
      if (result.is_ok()) return result;
      int code = result.unwrap_err().raw_os_error();
      if (code == EAGAIN || code == EWOULDBLOCK) return none;
      if (code != EINTR) return result;
    }
  }

  Option<Result<T>> poll(const PromiseContext &cx) override {
    if (!owner->can_retry(cx)) return none;
    while (auto ready = waiting->poll(cx)) {
      // Shutdown can follow a delivered readiness event before this poll.
      // Closing invalidates fd before waking, so no retry touches a reused
      // borrowed descriptor number.
      if (owner->cancelled) throw TaskCancelled();
      if (owner->fd < 0) {
        release();
        return Result<T>(err, Error::from_errno(EBADF));
      }
      if (ready.unwrap().is_err()) {
        release();
        return Result<T>(err, ready.unwrap().unwrap_err());
      }
      auto result = attempt(owner->fd, fn);
      if (result) {
        release();
        return result;
      }
      waiting = xpp::_::_extract_node(owner->arm(direction));
    }
    return none;
  }

  // Drop the wait before making its slot available to another operation.
  void release() {
    if (!waiting) return;
    waiting.reset();
    owner->slot(direction).active.store(false, std::memory_order_release);
  }

  Arc<AsyncFdState>                    owner;
  xEventMask                           direction;
  Func                                 fn;
  xpp::_::OwnPromiseNode<Result<void>> waiting;
};

} // namespace _
} // namespace io
} // namespace xpp

#endif // XPP_IO_ASYNC_FD_ADAPTER_H
