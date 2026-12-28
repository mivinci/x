/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * accept_queue.h - Distribute accepted sockets before event registration.
 */

#ifndef XPP_NET_ACCEPT_QUEUE_H
#define XPP_NET_ACCEPT_QUEUE_H

#include <cstddef>
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/sync/mpsc.h>
#include <xpp/vec.h>

#include <x/base/net_io.h>
#include <x/net/tcp.h>

namespace xpp {
namespace net {
namespace _ {

// No event registration or TLS state travels through the queue. Closing
// either end can discard a descriptor, including descriptor zero.
class AcceptedFd {
public:
  explicit AcceptedFd(int fd) : m_fd(fd) {}
  AcceptedFd(AcceptedFd &&other) noexcept : m_fd(other.release()) {}
  AcceptedFd &operator=(AcceptedFd &&other) noexcept {
    if (this != &other) {
      AcceptedFd old(std::move(*this));
      m_fd = other.release();
    }
    return *this;
  }
  ~AcceptedFd() {
    if (m_fd >= 0) xNetClose(m_fd);
  }
  int release() noexcept {
    int fd = m_fd;
    m_fd   = -1;
    return fd;
  }

private:
  int m_fd;
};

// One listener loop owns the sending ends. Each receiver is consumed on
// its target loop. Capacity covers accepted fds awaiting registration.
class AcceptQueue {
  using Permit      = sync::mpsc::SendPermit<AcceptedFd>;
  using Reservation = Result<Permit, sync::mpsc::ReserveError>;

public:
  using Receiver = sync::mpsc::Receiver<AcceptedFd>;

  AcceptQueue()                               = default;
  AcceptQueue(const AcceptQueue &)            = delete;
  AcceptQueue &operator=(const AcceptQueue &) = delete;

  // The owner closes the listener before dropping these registrations.
  void close() {
    m_waiter = none;
    m_permit = none;
    m_reservations.clear();
    m_senders.clear();
  }

  Receiver subscribe(size_t capacity) {
    auto queue = sync::mpsc::channel<AcceptedFd>(capacity);
    m_senders.push(std::move(queue.first));
    return std::move(queue.second);
  }

  // Reserve before accepting. When every queue is full, leave connections
  // in the backlog and listen for the first worker to free a slot.
  xErrno arm(xTcpListener listener, const PromiseContext &cx) {
    if (m_error != xErrno_Ok) return m_error;
    m_waiter = cx.waker();
    if (m_permit) return xErrno_Ok;
    if (m_reservations.empty() && !reserve()) {
      for (auto &sender : m_senders)
        m_reservations.push(xpp::_::_extract_node(sender.reserve()));
    }
    for (size_t i = 0; i < m_reservations.len(); ++i) {
      size_t index = (m_cursor + i) % m_senders.len();
      auto   slot  = m_reservations[index]->poll(cx);
      if (!slot) continue;
      m_reservations.clear();
      // The task driving a closed receiver publishes its own failure.
      if (!slot.unwrap()) return xErrno_Ok;
      m_permit = std::move(slot).unwrap().unwrap();
      m_cursor = (index + 1) % m_senders.len();
      break;
    }
    if (!m_permit) return xErrno_Ok;
    return xTcpListenerSetFdCallback(listener, &accepted, this);
  }

private:
  bool reserve() {
    for (size_t n = 0; n < m_senders.len(); ++n) {
      auto slot = m_senders[m_cursor].try_reserve();
      m_cursor  = (m_cursor + 1) % m_senders.len();
      if (slot) {
        m_permit = std::move(slot).unwrap();
        return true;
      }
    }
    return false;
  }

  static void accepted(xTcpListener listener, int fd, const sockaddr *, socklen_t, void *arg) {
    auto      &self = *static_cast<AcceptQueue *>(arg);
    AcceptedFd connection(fd);
    // A mask update can fail. Until the owner closes this listener, its
    // current accept batch may still deliver more descriptors.
    if (self.m_error != xErrno_Ok) return;
    auto sent = self.m_permit.take().unwrap().send(std::move(connection));
    if (sent && self.reserve()) return;
    self.m_error = xTcpListenerSetFdCallback(listener, nullptr, nullptr);
    self.m_waiter.unwrap().wake();
  }

  Vec<sync::mpsc::Sender<AcceptedFd>>      m_senders;
  Vec<xpp::_::OwnPromiseNode<Reservation>> m_reservations;
  Option<Permit>                           m_permit;
  Option<PromiseWaker>                     m_waiter;
  size_t                                   m_cursor = 0;
  xErrno                                   m_error  = xErrno_Ok;
};

} // namespace _
} // namespace net
} // namespace xpp

#endif // XPP_NET_ACCEPT_QUEUE_H
