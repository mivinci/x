/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * take.h - xpp::io::Take<R>: limited async reader.
 *
 * Wraps an AsyncReader with a byte limit. Returns Ok(0) once the
 * limit is reached, regardless of whether the inner reader has more
 * data. Essential for HTTP Content-Length parsing and protocol frame
 * boundaries.
 *
 * Satisfies the AsyncReader concept. Takes ownership of the inner
 * reader via move semantics. Pending reads retain the inner reader and
 * limit state, so moving or dropping Take does not invalidate them.
 */

#ifndef XPP_IO_TAKE_H
#define XPP_IO_TAKE_H

#include <sys/types.h>

#include <cstddef>
#include <utility>

#include <xpp/io/utils.h>

namespace xpp {
namespace io {

/**
 * @brief Reader that limits total bytes read from the inner reader.
 *
 * Usages:
 * @code
 *   Take<TcpStream> body(std::move(conn), content_length);
 *   auto data = co_await io::read_all(body);  // at most content_length bytes
 * @endcode
 *
 * @tparam R An asynchronous reader.
 * Only one read may be pending. The destination must outlive the operation.
 */
template <class R> class Take {
public:
  /** @brief Wrap a reader with a byte limit.
   *  @param reader Inner reader (moved in).
   *  @param limit Maximum total bytes to read before returning EOF. */
  Take(R reader, size_t limit) : m_inner(Arc<Inner>::make(std::move(reader), limit)) {}

  Take(Take &&) noexcept            = default;
  Take &operator=(Take &&) noexcept = default;
  Take(const Take &)                = delete;
  Take &operator=(const Take &)     = delete;

  ~Take() = default;

  /**
   * @brief Read at most `len` bytes, capped by remaining limit.
   *        Returns Ok(0) once the limit is reached (no inner read).
   */
  Promise<Result<size_t>> read(void *buf, size_t len) {
    if (!m_inner) return xpp::resolve(Result<size_t>(err, Error::from_errno(EBADF)));
    if (!len || !m_inner->remaining) return xpp::resolve(Result<size_t>(ok, 0));
    return _::operation<Result<size_t>, Read>(m_inner, buf, len);
  }

  /** @brief Remaining bytes before EOF. */
  size_t remaining() const {
    return m_inner ? m_inner->remaining : 0;
  }

private:
  struct Inner;
  using Read = _::BufferedIo<Inner, void *>;

  struct Inner {
    Inner(R &&reader, size_t limit) : m_reader(std::move(reader)), remaining(limit) {}

    Option<Result<size_t>> transfer(const PromiseContext &cx, _::PendingIo &pending, void *buf,
                                    size_t len) {
      if (!remaining) return Result<size_t>(ok, 0);
      size_t limit = len < remaining ? len : remaining;
      auto   n     = pending.read(cx, m_reader, buf, limit);
      if (n && n.unwrap()) remaining -= *n.unwrap();
      return n;
    }

    R      m_reader;
    size_t remaining;
    Read  *active = nullptr;
  };

  Arc<Inner> m_inner;
};

} // namespace io
} // namespace xpp

#endif // XPP_IO_TAKE_H
