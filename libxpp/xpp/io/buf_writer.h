/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * buf_writer.h - xpp::io::BufWriter<W>: buffered async writer.
 *
 * Wraps any AsyncWriter (TcpStream, fs::File, etc.) with an 8KB
 * internal buffer. A small write flushes older data only if it would
 * overflow the buffer. Writes of at least 8 KiB first flush pending
 * bytes, then write directly to the inner writer.
 *
 * Primary use case: building small messages (HTTP responses, framing
 * headers) without triggering a syscall on every write(). Multiple
 * small writes are coalesced into ~8KB chunks.
 *
 * Await flush() explicitly to send remaining buffered data. Destruction
 * discards any bytes still in the buffer.
 *
 * Composable: BufWriter satisfies the AsyncWriter concept, so it
 * works as the writer in io::copy or nested in another BufWriter.
 * Takes ownership of the inner writer via move semantics.
 *
 * A flush retries short writes. On failure or cancellation the buffer
 * retains the unsent suffix for the next flush.
 */

#ifndef XPP_IO_BUF_WRITER_H
#define XPP_IO_BUF_WRITER_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/utils.h>

namespace xpp {
namespace io {

/**
 * @brief Buffered async writer.
 *
 * Maintains an 8KB internal buffer (`_::kBufSize`). Small writes
 * accumulate in the buffer. When the buffer would overflow, pending
 * data is automatically flushed to the inner writer. Large writes
 * (>= 8KB) flush any pending data first, then bypass the buffer.
 *
 * Complete `flush()` before dropping the writer. Use `flush().await()`
 * at a synchronous entry point or `co_await flush()` in a coroutine.
 *
 * @tparam W An asynchronous writer. Write failures propagate through io::Result.
 */
template <class W> class BufWriter {
public:
  /** @brief Wrap an existing writer (takes ownership). */
  explicit BufWriter(W writer) : m_inner(Arc<Inner>::make(std::move(writer))) {}

  BufWriter(BufWriter &&) noexcept            = default;
  BufWriter &operator=(BufWriter &&) noexcept = default;
  BufWriter(const BufWriter &)                = delete;
  BufWriter &operator=(const BufWriter &)     = delete;

  /** @brief Destructor does NOT flush un-sent data. */
  ~BufWriter() = default;

  /**
   * @brief Write up to `len` bytes from `buf`. Three paths:
   *   1. len >= 8KB → flush pending + write directly.
   *   2. Would overflow → flush first, then buffer.
   *   3. Fits in buffer → memcpy, zero I/O.
   */
  Promise<Result<size_t>> write(const void *buf, size_t len) {
    if (!m_inner) return xpp::resolve(Result<size_t>(err, Error::from_errno(EBADF)));
    if (!len) return xpp::resolve(Result<size_t>(ok, 0));
    return _::operation<Result<size_t>, Write>(m_inner, buf, len);
  }

  /**
   * @brief Send all buffered data to the inner writer.
   *
   * MUST be called explicitly before dropping. The destructor does
   * NOT call flush(). After flush(), the buffer is empty.
   */
  Promise<Result<void>> flush() {
    if (!m_inner) return xpp::resolve(Result<void>(err, Error::from_errno(EBADF)));
    return _::operation<Result<size_t>, Write>(m_inner, nullptr, 0).map_ok([](size_t) {});
  }

  /** @brief Access the inner writer (non-const). */
  W &inner() {
    return m_inner->writer;
  }

  /** @brief Access the inner writer (const). */
  const W &inner() const {
    return m_inner->writer;
  }

private:
  struct Inner;
  using Write = _::BufferedIo<Inner, const void *>;

  struct Inner {
    explicit Inner(W &&writer) : writer(std::move(writer)) {}

    Option<Result<size_t>> transfer(const PromiseContext &cx, _::PendingIo &pending,
                                    const void *src, size_t len) {
      // A zero-length operation here is an explicit flush. A large write
      // bypasses the buffer once older bytes have reached the writer.
      if (!len || len >= _::kBufSize || len > _::kBufSize - buffer.end) {
        auto flushed = buffer.flush(cx, pending, writer);
        if (!flushed) return none;
        if (!flushed.unwrap()) return Result<size_t>(err, flushed.unwrap().unwrap_err());
        if (!len) return Result<size_t>(ok, 0);
        if (len >= _::kBufSize) return pending.write(cx, writer, src, len);
      }
      std::memcpy(buffer.data + buffer.end, src, len);
      buffer.end += len;
      return Result<size_t>(ok, len);
    }

    W         writer;
    _::Buffer buffer;
    Write    *active = nullptr;
  };
  Arc<Inner> m_inner;
};

} // namespace io
} // namespace xpp

#endif // XPP_IO_BUF_WRITER_H
