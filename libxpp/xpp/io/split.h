/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * split.h - xpp::io::split(): split a ReadWriter into read/write halves.
 *
 * Wraps any type with read() and write() in an Arc<T>, then returns
 * ReadHalf<T> and WriteHalf<T> that share the underlying stream.
 * In C++20, the template parameters are constrained by AsyncReadWriter;
 * C++11 builds use duck typing like the other io adapters.
 * Like tokio's io::split().
 */
#ifndef XPP_IO_SPLIT_H
#define XPP_IO_SPLIT_H

#include <cerrno>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/pair.h>

namespace xpp {
namespace io {

#if XPP_HAS_COROUTINES
#define XPP_IO_SPLIT_CONSTRAINT(T) AsyncReadWriter T
#else
#define XPP_IO_SPLIT_CONSTRAINT(T) class T
#endif

template <XPP_IO_SPLIT_CONSTRAINT(T)> class WriteHalf;

/** @brief Read half of a split ReadWriter. Satisfies AsyncReader.
 *  @tparam T Inner type satisfying both AsyncReader and AsyncWriter. */
template <XPP_IO_SPLIT_CONSTRAINT(T)> class ReadHalf {
public:
  ReadHalf()                                = default;
  ReadHalf(ReadHalf &&) noexcept            = default;
  ReadHalf &operator=(ReadHalf &&) noexcept = default;

  /** @brief Forward a read to the shared inner reader.
   *  @param buf Destination buffer.
   *  @param len Maximum bytes to read.
   *  @return Promise resolving to bytes read. */
  Promise<Result<size_t>> read(void *buf, size_t len) {
    auto *reader = m_inner.as_deref();
    if (!reader) return xpp::resolve(Result<size_t>(err, Error::from_errno(EBADF)));
    return _::transfer_result(reader->read(buf, len));
  }

private:
  Option<Arc<T>> m_inner;
  explicit ReadHalf(Arc<T> inner) : m_inner(std::move(inner)) {}
  template <XPP_IO_SPLIT_CONSTRAINT(U)> friend Pair<ReadHalf<U>, WriteHalf<U>> split(U stream);
};

/** @brief Write half of a split ReadWriter. Satisfies AsyncWriter.
 *  @tparam T Inner type satisfying both AsyncReader and AsyncWriter. */
template <XPP_IO_SPLIT_CONSTRAINT(T)> class WriteHalf {
public:
  WriteHalf()                                 = default;
  WriteHalf(WriteHalf &&) noexcept            = default;
  WriteHalf &operator=(WriteHalf &&) noexcept = default;

  /** @brief Forward a write to the shared inner writer.
   *  @param buf Source buffer.
   *  @param len Bytes to write.
   *  @return Promise resolving to bytes written. */
  Promise<Result<size_t>> write(const void *buf, size_t len) {
    auto *writer = m_inner.as_deref();
    if (!writer) return xpp::resolve(Result<size_t>(err, Error::from_errno(EBADF)));
    return _::transfer_result(writer->write(buf, len));
  }
  /** @brief Forward a flush to the shared inner writer.
   *  @return Promise that resolves when the flush completes. */
  Promise<Result<void>> flush() {
    auto *writer = m_inner.as_deref();
    if (!writer) return xpp::resolve(Result<void>(err, Error::from_errno(EBADF)));
    return _::flush_result(writer->flush());
  }

private:
  Option<Arc<T>> m_inner;
  explicit WriteHalf(Arc<T> inner) : m_inner(std::move(inner)) {}
  template <XPP_IO_SPLIT_CONSTRAINT(U)> friend Pair<ReadHalf<U>, WriteHalf<U>> split(U stream);
};

/** @brief Split a ReadWriter into separate ReadHalf and WriteHalf.
 *  @tparam T Inner type satisfying AsyncReadWriter.
 *  @param stream The stream to split (ownership is shared via Arc<T>).
 *  @return A pair of (read_half, write_half) sharing the same underlying stream. */
template <XPP_IO_SPLIT_CONSTRAINT(T)> Pair<ReadHalf<T>, WriteHalf<T>> split(T stream) {
  auto s  = Arc<T>::make(std::move(stream));
  auto rh = ReadHalf<T>(s); // copy first (refcount +1)
  auto wh = WriteHalf<T>(std::move(s));
  return xpp::make_pair(std::move(rh), std::move(wh));
}

#undef XPP_IO_SPLIT_CONSTRAINT

} // namespace io
} // namespace xpp

#endif
