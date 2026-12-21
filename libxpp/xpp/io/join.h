/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * join.h - xpp::io::join(): combine a reader and writer into one type.
 *
 * Joins a reader and writer into a single type satisfying both the
 * AsyncReader and AsyncWriter concepts in C++20. Useful when you have
 * separate read/write halves
 * (e.g., from simplex, or separate TcpStreams for each direction).
 *
 * C++11-compatible duck typing; C++20 builds additionally gain concept
 * constraints on the template parameters. No coroutines needed —
 * read/write forward to the inner reader/writer.
 */
#ifndef XPP_IO_JOIN_H
#define XPP_IO_JOIN_H

#include <utility>

#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/io/utils.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

#if XPP_HAS_COROUTINES
#define XPP_IO_JOIN_READ_CONSTRAINT(R)  AsyncReader R
#define XPP_IO_JOIN_WRITE_CONSTRAINT(W) AsyncWriter W
#else
#define XPP_IO_JOIN_READ_CONSTRAINT(R)  class R
#define XPP_IO_JOIN_WRITE_CONSTRAINT(W) class W
#endif

/** @brief Combines a reader and writer into a single bidirectional type.
 *  @tparam R Reader type satisfying AsyncReader.
 *  @tparam W Writer type satisfying AsyncWriter. */
template <XPP_IO_JOIN_READ_CONSTRAINT(R), XPP_IO_JOIN_WRITE_CONSTRAINT(W)> class Join {
public:
  /** @brief Construct from a reader and writer.
   *  @param reader Reader half (moved in).
   *  @param writer Writer half (moved in). */
  Join(R reader, W writer) : m_reader(std::move(reader)), m_writer(std::move(writer)) {}

  Join(Join &&) noexcept            = default;
  Join &operator=(Join &&) noexcept = default;
  Join(const Join &)                = delete;
  Join &operator=(const Join &)     = delete;

  /** @brief Forward a read to the inner reader.
   *  @param buf Destination buffer.
   *  @param len Maximum bytes to read.
   *  @return Promise resolving to bytes read. */
  Promise<Result<size_t>> read(void *buf, size_t len) {
    return _::transfer_result(m_reader.read(buf, len));
  }

  /** @brief Forward a write to the inner writer.
   *  @param buf Source buffer.
   *  @param len Bytes to write.
   *  @return Promise resolving to bytes written. */
  Promise<Result<size_t>> write(const void *buf, size_t len) {
    return _::transfer_result(m_writer.write(buf, len));
  }

  /** @brief Forward a flush to the inner writer.
   *  @return Promise that resolves when the flush completes. */
  Promise<Result<void>> flush() {
    return _::flush_result(m_writer.flush());
  }
  /** @brief Forward a close to the inner writer. */
  void close() {
    m_writer.close();
  }

private:
  R m_reader;
  W m_writer;
};

/** @brief Join a reader and writer into a single bidirectional type. */
template <XPP_IO_JOIN_READ_CONSTRAINT(R), XPP_IO_JOIN_WRITE_CONSTRAINT(W)>
Join<R, W> join(R reader, W writer) {
  return Join<R, W>(std::move(reader), std::move(writer));
}

#undef XPP_IO_JOIN_READ_CONSTRAINT
#undef XPP_IO_JOIN_WRITE_CONSTRAINT

} // namespace io
} // namespace xpp

#endif
