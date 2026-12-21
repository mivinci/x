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
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/handle.h>
#include <xpp/promise.h>

#include <x/base/socket.h>

namespace xpp {
namespace io {
namespace _ {

template <class T, class Error> Promise<T> fd_failure(const Error &error) {
  auto pair = xpp::async<T>();
  pair.second.reject(std::make_exception_ptr(error));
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
    if (scheduler->stopping()) return;

    // Register one edge-triggered source with an idle mask of 0. TCP already
    // has an xSocket registered with the backend; registering the same
    // descriptor twice fails on epoll and replaces kqueue filters, so reuse it.
    if (socket) {
      if (xSocketSetMask(socket, 0) != xErrno_Ok)
        throw std::runtime_error("socket registration failed");
      xSocketSetCallback(
        socket,
        [](xSocket, xEventMask mask, void *arg) { static_cast<AsyncFdState *>(arg)->notify(mask); },
        this);
    } else {
      source = xEventAdd(
        fd, 0,
        [](int, xEventMask mask, void *arg) { static_cast<AsyncFdState *>(arg)->notify(mask); },
        this);
      if (!source) return;
    }
    loop = current;
    scheduler->track(this);
  }

  struct Slot {
    PromiseResolver<void> ready;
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
  bool registered() const {
    return loop != nullptr;
  }

  bool can_retry(const PromiseContext &cx) const {
    if (thread != std::this_thread::get_id())
      throw std::logic_error("descriptor operation requires its owning thread");
    return fd < 0 || cx.require_loop(loop);
  }

  // Returns an unset Promise when direction is usable, or a Promise rejected
  // for a failed registration, wrong event loop, or busy direction slot.
  template <class T> Promise<T> check(xEventMask direction) {
    if (!loop) return fd_failure<T>(std::runtime_error("descriptor registration failed"));
    if (thread != std::this_thread::get_id() || loop != xEventLoopCurrent())
      return fd_failure<T>(std::logic_error("AsyncFd requires its owning event loop"));
    if (slot(direction).busy())
      return fd_failure<T>(std::logic_error("AsyncFd already has a waiter in this direction"));
    return {};
  }

  // One readiness waiter per direction. A duplicate returns a rejected
  // Promise without replacing the pending resolver.
  Promise<void> wait(xEventMask direction) {
    if (fd < 0) return xpp::resolve();
    auto error = check<void>(direction);
    if (error) return error;
    return arm(direction);
  }

  // Store the resolver only after the backend accepts the rearmed mask. A
  // dropped promise expires its ArcWeak resolver and leaves the slot reusable.
  Promise<void> arm(xEventMask direction) {
    // A dropped promise expires its weak resolver. Rearm on the next wait,
    // including on poll backends that suspend a delivered interest.
    auto pair = xpp::_::manual_promise<void>(&xpp::_::LoopState::get(loop));
    if (!set_mask(interests | direction)) {
      pair.second.reject(std::make_exception_ptr(std::runtime_error("descriptor rearm failed")));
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
      reader.ready.resolve();
      writer.ready.resolve();
    }
  }

  int   fd;
  bool  cancelled = false;
  void *resource() const {
    return socket_owner.get();
  }

private:
  bool set_mask(xEventMask mask) {
    auto result = socket ? xSocketSetMask(socket, mask) : xEventMod(source, mask);
    if (result != xErrno_Ok) return false;
    interests = mask;
    return true;
  }

  void notify(xEventMask mask) {
    // Only watch directions with an outstanding operation. An idle writable
    // socket must not keep a level-triggered loop busy. Clear the delivered
    // direction before waking its waiter so a retry re-arms explicitly.
    mask &= interests;
    if (!mask) return;
    if (!set_mask(interests & ~mask)) {
      auto error = std::make_exception_ptr(std::runtime_error("descriptor update failed"));
      reader.ready.reject(error);
      writer.ready.reject(error);
      return;
    }
    if (mask & xEvent_Read) reader.ready.resolve();
    if (mask & xEvent_Write) writer.ready.resolve();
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

inline ssize_t fd_count(ssize_t n) {
  return n;
}

template <class Addr> ssize_t fd_count(const std::pair<ssize_t, Addr> &result) {
  return result.first;
}

// Readiness is a hint. A syscall can still return EAGAIN after a notification.
// The operation keeps its direction slot until completion or drop and holds
// the shared registration so close() is observed before retrying a borrowed
// descriptor. A failed retry re-arms while the slot stays owned.
template <class T, class Func> struct FdOperation final : xpp::_::PromiseNode<T> {
  FdOperation(const Arc<AsyncFdState> &owner, xEventMask direction, Func fn, T failure)
      : owner(owner), direction(direction), fn(std::move(fn)), failure(std::move(failure)),
        waiting(xpp::_::_extract_node(owner->arm(direction))) {
    owner->slot(direction).active.store(true, std::memory_order_release);
  }

  ~FdOperation() {
    release();
  }

  static Option<T> attempt(int fd, Func &fn) {
    for (;;) {
      auto result = fn(fd);
      if (fd_count(result) >= 0) return result;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return none;
      if (errno != EINTR) return result;
    }
  }

  Option<T> poll(const PromiseContext &cx) override {
    if (!owner->can_retry(cx)) return none;
    while (waiting->poll(cx)) {
      // Shutdown can follow a delivered readiness event before this poll.
      // Closing invalidates fd before waking, so no retry touches a reused
      // borrowed descriptor number.
      if (owner->cancelled) throw TaskCancelled();
      if (owner->fd < 0) {
        release();
        return std::move(failure);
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

  // Clear slot ownership before releasing the wait. The destructor also runs
  // this when a pending promise is dropped.
  void release() {
    if (!waiting) return;
    waiting.reset();
    owner->slot(direction).active.store(false, std::memory_order_release);
  }

  Arc<AsyncFdState>            owner;
  xEventMask                   direction;
  Func                         fn;
  T                            failure;
  xpp::_::OwnPromiseNode<void> waiting;
};

} // namespace _
} // namespace io
} // namespace xpp

#endif // XPP_IO_ASYNC_FD_ADAPTER_H
