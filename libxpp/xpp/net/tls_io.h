/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_io.h - One bounded, connection-owned buffer per TLS direction.
 */

#ifndef XPP_NET_TLS_IO_H
#define XPP_NET_TLS_IO_H

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>

#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/net/tcp.h>

namespace xpp {
namespace net {
namespace _ {

// All transitions are serialized by the socket gate. Only the owner loop
// calls drive(). The TLS backend may require the exact same arguments on
// every retry, even when progress requires the opposite readiness event.
class TlsTransfer {
public:
  explicit TlsTransfer(xEventMask direction) : m_direction(direction) {}

  xEventMask interest() const {
    return m_want;
  }
  bool ready() const {
    return m_phase == Complete;
  }
  bool idle() const {
    return m_phase == Idle;
  }

  // A cancelled read leaves any decrypted bytes for the next reader.
  // A write already handed to TLS must finish with the original data.
  void detach() {
    if (m_phase == Queued || (ready() && writing())) reset();
    if (m_phase == Started && writing()) m_abandoned = true;
  }

  // A new writer may acquire the slot while an abandoned write drains.
  // Copy its prefix only once the buffer is available.
  Option<io::Result<size_t>> submit(void *output, const void *input, size_t len) {
    if (!len) return io::Result<size_t>(ok, 0u);
    if (m_abandoned) return none;
    if (ready()) return take(output, len);
    if (idle()) {
      size_t size = std::min<size_t>(len, 16384);
      if (m_data.try_resize(size, 0).is_err())
        return io::Result<size_t>(err, io::Error(io::ErrorKind::OutOfMemory));
      if (writing()) std::memcpy(m_data.data(), input, size);
      m_phase = Queued;
    }
    return none;
  }

  // Return true when the task should collect a result or try its submission
  // again. A detached read is allowed to finish in the same fixed buffer.
  bool drive(xTcpConn conn, xEventMask events) {
    if (m_phase != Queued && !(m_phase == Started && (!m_want || (events & m_want)))) return false;
    m_phase = Started;
    ssize_t count;
    do {
      count = writing() ? xTcpConnSend(conn, m_data.data(), m_data.len())
                        : xTcpConnRecv(conn, m_data.data(), m_data.len());
    } while (count < 0 && errno == EINTR);
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      int want = xTransportWant(xTcpConnTransport(conn));
      m_want   = m_direction;
      if (want == xTransportResult_WantRead) m_want = xEvent_Read;
      if (want == xTransportResult_WantWrite) m_want = xEvent_Write;
      return false;
    }
    m_want = 0;
    if (m_abandoned && count >= 0) {
      reset();
    } else {
      m_abandoned = false;
      m_error     = count < 0 ? errno : 0;
      m_count     = count < 0 ? 0 : static_cast<size_t>(count);
      m_phase     = Complete;
    }
    return true;
  }

  // Synchronous callers run on the owner. A would-block result retains
  // the stable arguments for a retry, without sending any further data in
  // the background. A subsequent asynchronous call may take over the retry.
  ssize_t try_io(xTcpConn conn, void *output, const void *input, size_t len) {
    if (!len) return 0;
    if (m_abandoned || (writing() && !idle() && !matches(input, len))) {
      errno = EBUSY;
      return -1;
    }
    auto result = submit(output, input, len);
    if (!result) {
      if (!drive(conn, m_want)) {
        m_synchronous = true;
        errno         = EAGAIN;
        return -1;
      }
      result = take(output, len);
    }
    if (result.unwrap().is_ok()) return static_cast<ssize_t>(result.unwrap().unwrap());
    int code = result.unwrap().unwrap_err().raw_os_error();
    errno    = code ? code : ENOMEM;
    return -1;
  }

  bool resume(const void *input, size_t len) {
    if (m_synchronous && writing() && !matches(input, len)) return false;
    if (m_synchronous) {
      // An earlier synchronous attempt has already reached the backend.
      // Cancellation must preserve its arguments even before dispatch.
      m_want        = 0;
      m_synchronous = false;
    }
    return true;
  }

  bool synchronous() const {
    return m_synchronous;
  }

private:
  bool writing() const {
    return m_direction == xEvent_Write;
  }
  bool matches(const void *input, size_t len) const {
    return len >= m_data.len() && std::memcmp(input, m_data.data(), m_data.len()) == 0;
  }

  io::Result<size_t> take(void *output, size_t len) {
    if (m_error) {
      auto error = io::Error::from_errno(m_error);
      reset();
      return err(error);
    }
    size_t n = std::min(m_count, len);
    if (!writing() && n) std::memcpy(output, m_data.data() + m_offset, n);
    m_offset += n;
    m_count -= n;
    if (!m_count || writing()) reset();
    return ok(n);
  }

  void reset() {
    m_want        = 0;
    m_phase       = Idle;
    m_offset      = 0;
    m_count       = 0;
    m_error       = 0;
    m_synchronous = false;
    m_abandoned   = false;
  }

  enum Phase {
    Idle,
    Queued,
    Started,
    Complete
  };
  const xEventMask m_direction;
  Vec<char>        m_data;
  Phase            m_phase       = Idle;
  xEventMask       m_want        = 0;
  size_t           m_offset      = 0;
  size_t           m_count       = 0;
  int              m_error       = 0;
  bool             m_abandoned   = false;
  bool             m_synchronous = false;
};

struct TlsIo {
  TlsTransfer reader{xEvent_Read};
  TlsTransfer writer{xEvent_Write};
};

} // namespace _
} // namespace net
} // namespace xpp

#endif // XPP_NET_TLS_IO_H
