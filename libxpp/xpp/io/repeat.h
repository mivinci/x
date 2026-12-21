/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * repeat.h - xpp::io::Repeat: infinite repeating byte reader.
 *
 * read() fills a valid destination with a repeating byte.
 * Useful for benchmarks and generating padding data.
 */
#ifndef XPP_IO_REPEAT_H
#define XPP_IO_REPEAT_H

#include <cstddef>
#include <cstring>

#include <xpp/io/error.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

/** @brief Infinite source of a single repeated byte. */
class Repeat {
public:
  /** @brief Create a repeater that fills buffers with the given byte.
   *  @param b The byte to repeat. */
  explicit Repeat(uint8_t b) : m_byte(b) {}

  /** @brief Fill buf with len copies of the repeat byte.
   *  @param buf Destination buffer.
   *  @param len Number of bytes to fill.
   *  @return Ok(len) or InvalidInput for a null, nonempty destination. */
  Promise<Result<size_t>> read(void *buf, size_t len) {
    if (!len) return xpp::resolve(Result<size_t>(ok, 0));
    if (!buf) return xpp::resolve(Result<size_t>(err, Error(ErrorKind::InvalidInput)));
    std::memset(buf, m_byte, len);
    return xpp::resolve(Result<size_t>(ok, len));
  }

private:
  uint8_t m_byte;
};

/** @brief Construct a Repeat reader that fills buffers with the given byte.
 *  @param byte The byte to repeat (default 0). */
inline Repeat repeat(uint8_t byte = 0) {
  return Repeat{byte};
}

} // namespace io
} // namespace xpp
#endif
