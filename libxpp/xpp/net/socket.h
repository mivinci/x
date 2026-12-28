/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * socket.h - A single reactor registration shared by transferable sockets.
 */

#ifndef XPP_NET_SOCKET_H
#define XPP_NET_SOCKET_H

#include <poll.h>

#include <cerrno>
#include <cstddef>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compiler.h>
#include <xpp/io/async_fd.h>
#include <xpp/net/tls_io.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/sys/internal.h>
#include <xpp/task/state.h>

#include <x/base/net_io.h>
#include <x/base/socket.h>
#include <x/net/tcp.h>

namespace xpp {
namespace net {
namespace _ {

class SocketState;
using SocketRef = Arc<SocketState>;

// The registration and each pending request own a reference. A queued
// mask update has a separate reference because close may run before it.
class SocketState final : public xpp::_::LoopTask, public xpp::_::ReadyTask {
  struct Slot {
    const void          *operation = nullptr;
    Option<PromiseWaker> waker;
    xEventMask           interest = 0;
    bool                 tls      = false;
  };

  struct Wake {
    Option<PromiseWaker> reader, writer;
    void                 notify() {
      if (reader) reader.unwrap().wake();
      if (writer) writer.unwrap().wake();
    }
  };

public:
  SocketState(int fd, xTcpConn conn)
      : descriptor(fd), connection(conn), loop(xEventLoopCurrent()),
        owner(xpp::_::LoopState::get(loop)) {
    if (conn && xTcpConnTransport(conn)->handshake) tls.reset(xpp::_::new_object<TlsIo>());
    cancel   = [](LoopTask *task) { static_cast<SocketState *>(task)->close(true); };
    dispatch = [](xpp::_::ReadyTask *entry, bool stopping) {
      auto *state = static_cast<SocketState *>(entry);
      state->update(0, true, stopping);
    };
  }

  // The constructor of OwnedSocket retains responsibility on exceptions.
  // After this call either the reactor or this failure path owns the fd.
  void open(const SocketRef &self) {
    auto callback = [](xSocket, xEventMask mask, void *arg) {
      static_cast<SocketState *>(arg)->update(mask, false, false);
    };
    if (owner->stopping()) {
      registration_error = xErrno_Cancelled;
    } else if (connection) {
      socket             = xTcpConnSocket(connection);
      registration_error = xSocketSetMask(socket, 0);
      if (registration_error == xErrno_Ok)
        registration_error = xSocketSetCallback(socket, callback, this);
    } else {
      socket = xSocketCreateFromFd(descriptor, 0, callback, this);
      if (!socket) registration_error = xErrno_SysError;
    }
    if (registration_error != xErrno_Ok) {
      closing = true;
      if (connection)
        xTcpConnClose(connection);
      else
        xNetClose(descriptor);
      return;
    }
    registration = self;
    owner->track(this);
  }

  bool usable_here() const {
    return !owner->is_owner() || owner->is_current_loop();
  }

  bool can_retry(const PromiseContext &cx) {
    sys::_::Lock lock(gate);
    if (cancelled) {
      lock.unlock();
      cx.cancel();
      return false;
    }
    return closing || !owner->is_owner() || cx.require_loop(loop);
  }

  bool idle() {
    sys::_::Lock lock(gate);
    return !reader.operation && !writer.operation;
  }

  int fd() {
    sys::_::Lock lock(gate);
    return closing ? -1 : descriptor;
  }

  // Short uses may overlap close. Never keep the descriptor beyond the
  // lease, and never call a reactor API on a foreign worker.
  bool acquire(xEventMask direction, const void *operation) {
    sys::_::Lock lock(gate);
    if (closing) {
      errno = EBADF;
      return false;
    }
    if (direction) {
      auto &s = slot(direction);
      if (s.operation) {
        errno = EBUSY;
        return false;
      }
      if (tls && !owner->is_current_loop()) {
        errno = EOPNOTSUPP;
        return false;
      }
      s.operation = operation;
    }
    ++users;
    return true;
  }

  void release(xEventMask direction) {
    sys::_::Lock lock(gate);
    if (direction) slot(direction).operation = nullptr;
    release_locked();
  }

  ssize_t try_tls(xEventMask direction, void *out, const void *in, size_t len) {
    sys::_::Lock lock(gate);
    return transfer(direction).try_io(connection, out, in, len);
  }

  void close(bool shutdown = false) {
    Wake              wake;
    Option<SocketRef> keep;
    sys::_::Lock      lock(gate);
    if (!registration || (closing && !shutdown)) return;
    if (!closing) {
      closing     = true;
      cancelled   = shutdown;
      wake.reader = reader.waker.take();
      wake.writer = writer.waker.take();
    }
    if (shutdown) {
      // Only bounded, nonblocking syscalls can hold a lease. The reactor
      // cannot exit with such a call still using its descriptor.
      while (users)
        drained.wait(lock);
    }
    if (!users && owner->is_owner()) {
      keep = registration.take();
      lock.unlock();
      retire();
    } else {
      // A task's join includes the owner's deregistration, even when the
      // owner runs independently of the task's worker pool.
      cleanup.begin();
      if (!users) schedule();
      lock.unlock();
    }
    wake.notify();
  }

  const int      descriptor;
  const xTcpConn connection;
  xErrno         registration_error = xErrno_Ok;
  Own<TlsIo>     tls;

private:
  friend class SocketRequest;

  Slot &slot(xEventMask direction) {
    return direction == xEvent_Read ? reader : writer;
  }

  TlsTransfer &transfer(xEventMask direction) {
    return direction == xEvent_Read ? tls->reader : tls->writer;
  }

  void schedule() {
    if (queued || !registration) return;
    queued = registration;
    if (!owner->enqueue(this)) queued = none;
  }

  void release_locked() {
    if (!--users && closing) {
      drained.notify_one();
      schedule();
    }
  }

  void retire() {
    xListDel(this);
    const bool rebind = loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    if (connection)
      xTcpConnClose(connection);
    else
      xSocketDestroy(socket);
    if (rebind) xEventLoopLeave();
    cleanup.finish();
  }

  // Rearming an unchanged mask need not generate another edge on kqueue.
  // Recheck after registration, including when a waiter was replaced.
  xEventMask probe(xEventMask mask) const {
#if X_SIMULATION
    // The simulation checks the new interest on its next dispatch. poll()
    // would report POLLNVAL and continuously wake a blocked operation.
    if (xSimIsFd(descriptor)) return 0;
#endif
    pollfd pfd{};
    pfd.fd = descriptor;
    if (mask & xEvent_Read) pfd.events |= POLLIN;
    if (mask & xEvent_Write) pfd.events |= POLLOUT;
    int rc;
    do {
      rc = ::poll(&pfd, 1, 0);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return mask;
    xEventMask ready = 0;
    if (pfd.revents & POLLIN) ready |= xEvent_Read;
    if (pfd.revents & POLLOUT) ready |= xEvent_Write;
    return ready;
  }

  void signal(Slot &s, xEventMask events, Option<PromiseWaker> &wake) {
    if (s.interest & events) {
      s.interest = 0;
      wake       = s.waker.take();
    }
  }

  xEventMask interest() const {
    auto mask = reader.interest | writer.interest;
    if (tls) {
      if (!tls->reader.synchronous()) mask |= tls->reader.interest();
      if (!tls->writer.synchronous()) mask |= tls->writer.interest();
    }
    return mask;
  }

  void drive(xEventMask events, Wake &wake) {
    if (tls) {
      if (!tls->writer.synchronous() && tls->writer.drive(connection, events) && writer.tls)
        wake.writer = writer.waker.take();
      if (!tls->reader.synchronous() && tls->reader.drive(connection, events) && reader.tls)
        wake.reader = reader.waker.take();
      if (tls->reader.ready()) events |= xEvent_Read;
    }
    signal(reader, events, wake.reader);
    signal(writer, events, wake.writer);
  }

  void update(xEventMask events, bool from_queue, bool stopping) {
    Wake              wake;
    Option<SocketRef> keep;
    sys::_::Lock      lock(gate);
    if (from_queue) keep = queued.take();
    if (stopping || !registration) return;
    if (!closing) {
      drive(events, wake);
      auto mask = interest();
      auto rc   = xSocketSetMask(socket, mask);
      if (rc == xErrno_Ok && mask && from_queue) {
        auto ready = probe(mask);
        if (ready) {
          drive(ready, wake);
          rc = xSocketSetMask(socket, interest());
        }
      }
      if (rc != xErrno_Ok) {
        registration_error = rc;
        closing            = true;
        if (!wake.reader) wake.reader = reader.waker.take();
        if (!wake.writer) wake.writer = writer.waker.take();
      }
    }
    if (closing && !users) {
      keep = registration.take();
      lock.unlock();
      retire();
    } else {
      lock.unlock();
    }
    wake.notify();
  }

  const xEventLoop      loop;
  const xpp::_::LoopRef owner;
  xSocket               socket = nullptr;
  sys::_::Mutex         gate;
  sys::_::Condvar       drained;
  unsigned              users     = 0;
  bool                  closing   = false;
  bool                  cancelled = false;
  Slot                  reader, writer;
  Option<SocketRef>     registration, queued;
  xpp::_::TaskCleanup   cleanup;
};
// The address of the request is its slot identity. Destruction only
// retracts that identity. A later request can immediately reuse the slot,
// even while the owner still has an update for the old mask queued.
class SocketRequest {
public:
  SocketRequest(const SocketRef &ref, xEventMask direction) : state(ref), direction(direction) {
    sys::_::Lock lock(state->gate);
    auto        &s = state->slot(direction);
    if (state->closing) return;
    if (!state->usable_here()) {
      failure = "socket requires its owning loop on this thread";
    } else if (s.operation) {
      failure = "socket already has an operation in this direction";
    } else {
      s.operation = this;
      active      = true;
    }
  }

  ~SocketRequest() {
    if (!active) return;
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    auto                &s = state->slot(direction);
    if (s.operation != this) return;
    bool update = s.interest || s.tls;
    if (s.tls) state->transfer(direction).detach();
    old = s.waker.take();
    clear(s);
    if (update && !state->closing) state->schedule();
  }

  template <class T, class Func>
  Option<io::Result<T>> poll(const PromiseContext *cx, Func &fn, bool wait) {
    if (failure) {
      if (cx) XPP_THROW_AS(std::logic_error, failure);
      return none;
    }
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    auto                &s = state->slot(direction);
    if (state->closing) {
      if (active && state->cancelled) return report_cancel(cx, lock);
      if (active) clear(s);
      if (state->registration_error != xErrno_Ok)
        return io::Result<T>(err, io::Error::from_xerrno(state->registration_error));
      return fn.closed();
    }
    if (cx && state->owner->is_owner() && !cx->require_loop(state->loop)) return none;
    old = s.waker.take();
    if (!s.interest) {
      if (wait && !cx) {
        s.interest = direction;
        if (state->tls && state->transfer(direction).synchronous())
          s.interest = state->transfer(direction).interest();
      } else {
        ++state->users;
        lock.unlock();
        auto result = fn(state->descriptor);
        lock.lock();
        state->release_locked();
        if (result) {
          clear(s);
          return result;
        }
        if (state->closing) {
          if (state->cancelled) return report_cancel(cx, lock);
          clear(s);
          return fn.closed();
        }
        s.interest = direction;
      }
      state->schedule();
    }
    if (cx) s.waker = cx->waker();
    return none;
  }

  Option<io::Result<size_t>> poll_tls(const PromiseContext *cx, void *out, const void *in,
                                      size_t len) {
    if (failure) {
      if (cx) XPP_THROW_AS(std::logic_error, failure);
      return none;
    }
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state->gate);
    auto                &s = state->slot(direction);
    if (state->closing) {
      if (active && state->cancelled) return report_cancel(cx, lock);
      if (active) clear(s);
      auto rc = state->registration_error;
      return io::Result<size_t>(err, rc == xErrno_Ok ? io::Error::from_errno(EBADF)
                                                     : io::Error::from_xerrno(rc));
    }
    if (cx && state->owner->is_owner() && !cx->require_loop(state->loop)) return none;
    old            = s.waker.take();
    auto &transfer = state->transfer(direction);
    if (!len) {
      clear(s);
      return io::Result<size_t>(ok, 0u);
    }
    // A prior cancelled read can already have data available. Consume
    // staged bytes only when a reader actually polls for them.
    if (!cx && transfer.ready()) return none;
    if (!transfer.resume(in, len)) {
      clear(s);
      return io::Result<size_t>(err, io::Error::from_errno(EBUSY));
    }
    s.tls       = true;
    auto result = transfer.submit(out, in, len);
    if (result) {
      clear(s);
      return result;
    }
    if (cx) s.waker = cx->waker();
    state->schedule();
    return none;
  }

private:
  static None report_cancel(const PromiseContext *cx, sys::_::Lock &lock) {
    lock.unlock();
    // A constructor probe has no context. Keep the slot active so the first
    // real poll observes cancellation even if shutdown raced the syscall.
    return cx ? cx->cancel() : none;
  }

  void clear(SocketState::Slot &s) {
    s.operation = nullptr;
    s.tls       = false;
    s.interest  = 0;
    active      = false;
  }

  SocketRef   state;
  xEventMask  direction;
  const char *failure = nullptr;
  bool        active  = false;
};

template <class T, class Func> struct SocketTransfer {
  Func                  syscall;
  Option<io::Result<T>> operator()(int fd) {
    return io::_::fd_attempt<T>(fd, syscall);
  }
  io::Result<T> closed() const {
    return err(io::Error::from_errno(EBADF));
  }
};

struct SocketWait {
  Option<io::Result<void>> operator()(int) const {
    return io::Result<void>(ok);
  }
  io::Result<void> closed() const {
    return io::Result<void>(ok);
  }
};

template <class T, class Func> struct SocketIo final : xpp::_::PromiseNode<io::Result<T>> {
  SocketIo(const SocketRef &state, xEventMask direction, Func fn, bool wait)
      : request(state, direction), fn(std::move(fn)),
        result(request.poll<T>(nullptr, this->fn, wait)) {}
  Option<io::Result<T>> poll(const PromiseContext &cx) override {
    if (result) return std::move(result);
    return request.poll<T>(&cx, fn, false);
  }
  SocketRequest         request;
  Func                  fn;
  Option<io::Result<T>> result;
};

struct TlsRequest final : xpp::_::PromiseNode<io::Result<size_t>> {
  TlsRequest(const SocketRef &state, xEventMask direction, void *out, const void *in, size_t len)
      : request(state, direction), out(out), in(in), len(len),
        result(request.poll_tls(nullptr, out, in, len)) {}
  Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
    if (result) return std::move(result);
    return request.poll_tls(&cx, out, in, len);
  }
  SocketRequest              request;
  void                      *out;
  const void                *in;
  size_t                     len;
  Option<io::Result<size_t>> result;
};

class OwnedSocket {
public:
  OwnedSocket() = default;

  explicit OwnedSocket(int fd) {
    XPP_TRY {
      init(fd, nullptr);
    }
    XPP_CATCH(...) {
      xNetClose(fd);
      XPP_RETHROW();
    }
  }

  explicit OwnedSocket(xTcpConn conn) {
    XPP_TRY {
      init(xSocketFd(xTcpConnSocket(conn)), conn);
    }
    XPP_CATCH(...) {
      xTcpConnClose(conn);
      XPP_RETHROW();
    }
  }

  ~OwnedSocket() {
    close();
  }
  OwnedSocket(OwnedSocket &&) noexcept = default;
  OwnedSocket &operator=(OwnedSocket &&other) noexcept {
    if (this != &other) {
      close();
      m_state = std::move(other.m_state);
    }
    return *this;
  }

  SocketState *state() const {
    return m_state.as_deref();
  }
  int fd() const {
    return state() ? state()->fd() : -1;
  }
  bool is_closed() const {
    return fd() < 0;
  }

  void close() {
    if (state()) state()->close();
  }

  class Lease {
  public:
    explicit Lease(const OwnedSocket &socket, xEventMask direction = 0)
        : m_state(socket.state()), m_direction(direction) {
      if (!m_state)
        errno = EBADF;
      else if (!m_state->acquire(direction, this))
        m_state = nullptr;
    }
    Lease(const Lease &)            = delete;
    Lease &operator=(const Lease &) = delete;
    ~Lease() {
      if (m_state) {
        int saved = errno;
        m_state->release(m_direction);
        errno = saved;
      }
    }
    explicit operator bool() const {
      return m_state != nullptr;
    }
    int fd() const {
      return m_state->descriptor;
    }

  private:
    SocketState *m_state;
    xEventMask   m_direction;
  };

  Promise<io::Result<void>> readable() const {
    return wait(xEvent_Read);
  }
  Promise<io::Result<void>> writable() const {
    return wait(xEvent_Write);
  }

  template <class T = size_t, class Pointer, class Func>
  Promise<io::Result<T>> perform(xEventMask direction, Pointer buf, size_t len, Func fn) const {
    if (is_closed()) return xpp::resolve(io::Result<T>(err, io::Error::from_errno(EBADF)));
    if (!buf && len)
      return xpp::resolve(io::Result<T>(err, io::Error(io::ErrorKind::InvalidInput)));
    auto call      = [buf, len, fn](int fd) { return fn(fd, buf, len); };
    using Transfer = SocketTransfer<T, decltype(call)>;
    return io::_::operation<io::Result<T>, SocketIo<T, Transfer>>(ref(), direction,
                                                                  Transfer{std::move(call)}, false);
  }

  Promise<io::Result<size_t>> tcp_io(xEventMask direction, void *out, const void *in, size_t len) {
    if (state() && state()->tls) {
      if (is_closed()) return xpp::resolve(io::Result<size_t>(err, io::Error::from_errno(EBADF)));
      if (!out && !in && len)
        return xpp::resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::InvalidInput)));
      return io::_::operation<io::Result<size_t>, TlsRequest>(ref(), direction, out, in, len);
    }
    auto conn = state() ? state()->connection : nullptr;
    if (direction == xEvent_Read)
      return perform(direction, out, len, [conn](int, void *data, size_t n) {
        return io::_::fd_result(xTcpConnRecv(conn, data, n));
      });
    return perform(direction, in, len, [conn](int, const void *data, size_t n) {
      return io::_::fd_result(xTcpConnSend(conn, static_cast<const char *>(data), n));
    });
  }

  ssize_t try_tcp(xEventMask direction, void *out, const void *in, size_t len) {
    Lease lease(*this, direction);
    if (!lease) return -1;
    if (!out && !in && len) {
      errno = EINVAL;
      return -1;
    }
    if (state()->tls) return state()->try_tls(direction, out, in, len);
    if (direction == xEvent_Read) return xTcpConnRecv(state()->connection, out, len);
    return xTcpConnSend(state()->connection, static_cast<const char *>(in), len);
  }

private:
  void init(int fd, xTcpConn conn) {
    auto ref = SocketRef::make(fd, conn);
    ref->open(ref);
    m_state = std::move(ref);
  }

  SocketRef ref() const {
    auto copy = m_state;
    return copy.take();
  }

  Promise<io::Result<void>> wait(xEventMask direction) const {
    if (is_closed()) return xpp::resolve(io::Result<void>(ok));
    return io::_::operation<io::Result<void>, SocketIo<void, SocketWait>>(ref(), direction,
                                                                          SocketWait{}, true);
  }

  mutable Option<SocketRef> m_state;
};

} // namespace _
} // namespace net
} // namespace xpp

#endif // XPP_NET_SOCKET_H
