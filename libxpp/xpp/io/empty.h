/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * empty.h - xpp::io::Empty: always-EOF async reader.
 *
 * Satisfies the AsyncReader concept. read() always returns Ok(0) for EOF.
 * Useful for testing, default values, and placeholder readers.
 */

#ifndef XPP_IO_EMPTY_H
#define XPP_IO_EMPTY_H

#include <cstddef>

#include <xpp/io/error.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

/** @brief Always-EOF async reader. Satisfies AsyncReader concept. */
struct Empty {
  Promise<Result<size_t>> read(void *, size_t) {
    return xpp::resolve(Result<size_t>(ok, 0));
  }
};

/** @brief Create an Empty reader (satisfies AsyncReader concept). */
inline Empty empty() {
  return Empty{};
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_EMPTY_H
