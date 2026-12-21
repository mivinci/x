/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sink.h - xpp::io::Sink: write-discarding async writer.
 *
 * Discard written bytes and return Ok(len). A null pointer with a
 * nonzero length returns InvalidInput.
 */

#ifndef XPP_IO_SINK_H
#define XPP_IO_SINK_H

#include <cstddef>

#include <xpp/io/error.h>
#include <xpp/promise.h>

namespace xpp {
namespace io {

/** @brief Write-discarding async writer. Satisfies AsyncWriter concept. */
struct Sink {
  Promise<Result<size_t>> write(const void *buf, size_t len) {
    if (!len) return xpp::resolve(Result<size_t>(ok, 0));
    if (!buf) return xpp::resolve(Result<size_t>(err, Error(ErrorKind::InvalidInput)));
    return xpp::resolve(Result<size_t>(ok, len));
  }

  Promise<Result<void>> flush() {
    return xpp::resolve(Result<void>(ok));
  }
};

/** @brief Create a Sink writer (satisfies AsyncWriter concept). */
inline Sink sink() {
  return Sink{};
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_SINK_H
