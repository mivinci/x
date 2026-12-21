/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * async_fd.h - AsyncFd: reactive async I/O for non-blocking file descriptors.
 *
 * The registration is owned by shared state on the current event loop and
 * survives moves of AsyncFd. Direct operations try the syscall first and wait
 * for readiness on EAGAIN. Each direction permits one pending waiter.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_IO_ASYNC_FD_H
#define XPP_IO_ASYNC_FD_H

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/async_fd_adapter.h>
#include <xpp/io/error.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>

#include <x/base/base.h>
#include <x/base/event.h>

namespace xpp {
namespace net {
class TcpStream;
class UdpSocket;
} // namespace net
namespace io {

namespace _ {

/** @brief Set fd to non-blocking + close-on-exec. Returns 0 on success, -1 on error. */
inline int set_nonblocking(int fd) noexcept {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return -1;
  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
#ifdef FD_CLOEXEC
  int fdflags = fcntl(fd, F_GETFD, 0);
  if (fdflags >= 0) fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
#endif
  return 0;
}

} // namespace _

/**
 * @brief Move-only registration for a nonblocking descriptor on the current loop.
 *
 * Construction registers the descriptor once on the current event loop.
 * Each direction (read and write) permits one pending waiter. A second wait
 * or direct operation in the same direction returns a Promise rejected with
 * std::logic_error and leaves the first pending. The two directions are
 * independent. Dropping a pending Promise releases its slot for a later
 * waiter.
 *
 * Registration and syscall failures resolve with an io::Error.
 * A new operation on another loop rejects with std::logic_error.
 * If a pending syscall still requires this loop, a synchronous caller on the
 * same thread can retry the named promise after restoring its WaitScope.
 *
 * Construct, use and destroy this wrapper on its owner loop's thread. close()
 * resolves pending and future waits with Ok and transfers with EBADF.
 * With own == true, close() and the destructor call ::close(fd). With
 * own == false (the default), the caller must keep the borrowed descriptor
 * open until the registration is closed. Moves preserve the registration.
 * A moved-from wrapper is closed (fd() == -1). Destroying the owning loop
 * rejects outstanding waits and transfers with xpp::TaskCancelled.
 */
class AsyncFd {
public:
  /**
   * @brief Register fd once on the current event loop.
   *
   * @param fd   File descriptor to register.
   * @param own  If true, close() and the destructor call ::close(fd).
   *             If false (default), the caller keeps ownership and must
   *             keep fd open until the registration is closed.
   */
  explicit AsyncFd(int fd, bool own = false) try : m_state(Arc<_::AsyncFdState>::make(fd, own)) {
  } catch (...) {
    if (own && fd >= 0) ::close(fd);
    throw;
  }

  ~AsyncFd() {
    close();
  }

  AsyncFd(AsyncFd &&) noexcept = default;
  AsyncFd &operator=(AsyncFd &&other) noexcept {
    if (this != &other) {
      close();
      m_state = std::move(other.m_state);
    }
    return *this;
  }
  AsyncFd(const AsyncFd &)            = delete;
  AsyncFd &operator=(const AsyncFd &) = delete;

  /**
   * @brief Wait for readability.
   *
   * Resolves on the next readiness report, or immediately if already closed.
   * A second pending read-direction wait or direct read rejects with
   * std::logic_error without replacing the first; writable() is independent.
   */
  Promise<Result<void>> readable() const {
    return m_state ? m_state->wait(xEvent_Read) : xpp::resolve(Result<void>(ok));
  }

  /**
   * @brief Wait for writability.
   *
   * Resolves on the next readiness report, or immediately if already closed.
   * A second pending write-direction wait or direct write rejects with
   * std::logic_error without replacing the first; readable() is independent.
   */
  Promise<Result<void>> writable() const {
    return m_state ? m_state->wait(xEvent_Write) : xpp::resolve(Result<void>(ok));
  }

  /**
   * @brief Settle pending and future waits and release the registration.
   *
   * Pending waits resolve. Calls ::close(fd) only when own == true; with
   * own == false the caller remains responsible for closing the descriptor.
   */
  void close() {
    if (m_state) m_state->close();
  }

  /// Raw descriptor, or -1 after close() or when moved from.
  int fd() const {
    return m_state ? m_state->fd : -1;
  }
  /// True after close() or when moved from.
  bool is_closed() const {
    return fd() < 0;
  }

private:
  friend class net::TcpStream;
  friend class net::UdpSocket;
  friend Promise<Result<size_t>> read(AsyncFd &, void *, size_t);
  friend Promise<Result<size_t>> write(AsyncFd &, const void *, size_t);

  // Reuse the existing backend registration. Its owner releases the
  // transport and then the socket on either close or loop shutdown.
  AsyncFd(xSocket socket, _::AsyncFdState::SocketOwner owner)
      : m_state(Arc<_::AsyncFdState>::make(xSocketFd(socket), false, socket, std::move(owner))) {}

  // A closed wrapper resolves failure without calling fn. A busy slot rejects
  // without replacing the pending waiter or operation in that direction.
  template <class T = size_t, class Pointer, class Func>
  Promise<Result<T>> perform(xEventMask direction, Pointer buf, size_t len, Func fn) const {
    if (is_closed()) return xpp::resolve(Result<T>(err, Error::from_errno(EBADF)));
    auto error = m_state->check<T>(direction);
    if (error) return error;
    if (!buf && len) return xpp::resolve(Result<T>(err, Error(ErrorKind::InvalidInput)));

    // Keep zero-length transfers on the syscall path for empty datagrams.
    auto transfer   = [buf, len, fn](int fd) { return fn(fd, buf, len); };
    using Operation = _::FdOperation<T, decltype(transfer)>;
    auto result     = Operation::attempt(fd(), transfer);
    if (result) return xpp::resolve(std::move(result).unwrap());
    return _::operation<Result<T>, Operation>(m_state, direction, std::move(transfer));
  }

  Arc<_::AsyncFdState> m_state;
};

/// Async read: try ::read immediately; on EAGAIN wait for readability and retry.
inline Promise<Result<size_t>> read(AsyncFd &io, void *buf, size_t len) {
  return io.perform(xEvent_Read, buf, len, [](int fd, void *data, size_t size) {
    return _::fd_result(::read(fd, data, size));
  });
}

/// Async write: try ::write immediately; on EAGAIN wait for writability and retry.
inline Promise<Result<size_t>> write(AsyncFd &io, const void *buf, size_t len) {
  return io.perform(xEvent_Write, buf, len, [](int fd, const void *data, size_t size) {
    return _::fd_result(::write(fd, data, size));
  });
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_ASYNC_FD_H
