/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ring_buf.h - xpp::io::_::RingBuf: shared ring buffer for pipes.
 *
 * One loop owns each pipe. A pending operation retains its storage
 * and unregisters its waker on cancellation.
 */

#ifndef XPP_IO_RING_BUF_H
#define XPP_IO_RING_BUF_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/io/utils.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

namespace xpp {
namespace io {
namespace _ {

struct RingBuf {
  struct Waiter {
    Option<PromiseWaker> waker;
    void                 wake() {
      if (waker) waker.take().unwrap().wake();
    }
  };

  Vec<uint8_t> buf;
  size_t       rpos   = 0;
  size_t       wpos   = 0;
  size_t       count  = 0;
  bool         closed = false;
  Waiter      *reader = nullptr;
  Waiter      *writer = nullptr;

  explicit RingBuf(size_t size) {
    if (!size) XPP_THROW_AS(std::invalid_argument, "pipe capacity must be positive");
    buf.resize(size, static_cast<uint8_t>(0));
  }

  size_t do_read(void *dst, size_t len) noexcept;
  size_t do_write(const void *src, size_t len) noexcept;

  void close() {
    if (closed) return;
    closed = true;
    if (reader) reader->wake();
    if (writer) writer->wake();
  }
};

// Keep the registration until the scheduled poll has taken the bytes
// or space. A second operation cannot replace the first one's waker.
template <class Owner> struct PipeOperation : xpp::_::PromiseNode<Result<size_t>>, RingBuf::Waiter {
  PipeOperation(const Arc<Owner> &owner, RingBuf &ring, RingBuf::Waiter *&slot)
      : owner(owner), ring(ring), slot(slot) {}

  ~PipeOperation() {
    if (slot == this) slot = nullptr;
  }

  Option<Result<size_t>> poll(const PromiseContext &cx) final {
    if (slot && slot != this)
      XPP_THROW_AS(std::logic_error, "pipe already has a waiter in this direction");
    auto result = transfer();
    if (result) {
      slot  = nullptr;
      waker = none;
    } else {
      waker = cx.waker();
      slot  = this;
    }
    return result;
  }

  virtual Option<Result<size_t>> transfer() = 0;
  Arc<Owner>                     owner;
  RingBuf                       &ring;
  RingBuf::Waiter              *&slot;
};

template <class Owner> struct PipeRead final : PipeOperation<Owner> {
  PipeRead(const Arc<Owner> &owner, RingBuf &ring, void *dst, size_t len)
      : PipeOperation<Owner>(owner, ring, ring.reader), dst(dst), len(len) {}

  Option<Result<size_t>> transfer() override {
    auto &ring = this->ring;
    if (!len) return Result<size_t>(ok, 0);
    if (!dst) return Result<size_t>(err, Error(ErrorKind::InvalidInput));
    if (!ring.count) {
      if (ring.closed) return Result<size_t>(ok, 0);
      return none;
    }
    auto result = Result<size_t>(ok, ring.do_read(dst, len));
    if (ring.writer) ring.writer->wake();
    return result;
  }

  void  *dst;
  size_t len;
};

template <class Owner> struct PipeWrite final : PipeOperation<Owner> {
  PipeWrite(const Arc<Owner> &owner, RingBuf &ring, const void *src, size_t len)
      : PipeOperation<Owner>(owner, ring, ring.writer), src(src), len(len) {}

  Option<Result<size_t>> transfer() override {
    auto &ring = this->ring;
    if (!len) return Result<size_t>(ok, 0);
    if (!src) return Result<size_t>(err, Error(ErrorKind::InvalidInput));
    if (ring.closed) return Result<size_t>(err, Error(ErrorKind::BrokenPipe));
    size_t available = ring.buf.len() - ring.count;
    if (!available) return none;
    auto result = Result<size_t>(ok, ring.do_write(src, len < available ? len : available));
    if (ring.reader) ring.reader->wake();
    return result;
  }

  const void *src;
  size_t      len;
};

inline size_t RingBuf::do_read(void *dst, size_t len) noexcept {
  size_t n     = len < count ? len : count;
  size_t first = rpos;
  if (first + n > buf.len()) {
    size_t chunk = buf.len() - first;
    std::memcpy(dst, buf.data() + first, chunk);
    size_t rem = n - chunk;
    std::memcpy(static_cast<uint8_t *>(dst) + chunk, buf.data(), rem);
    rpos = rem;
  } else {
    std::memcpy(dst, buf.data() + first, n);
    rpos = first + n;
  }
  count -= n;
  return n;
}

inline size_t RingBuf::do_write(const void *src, size_t len) noexcept {
  const uint8_t *s   = static_cast<const uint8_t *>(src);
  size_t         pos = wpos;
  if (pos + len > buf.len()) {
    size_t chunk = buf.len() - pos;
    std::memcpy(buf.data() + pos, s, chunk);
    size_t rem = len - chunk;
    std::memcpy(buf.data(), s + chunk, rem);
    wpos = rem;
  } else {
    std::memcpy(buf.data() + pos, s, len);
    wpos = pos + len;
  }
  count += len;
  return len;
}

} // namespace _
} // namespace io
} // namespace xpp

#endif // XPP_IO_RING_BUF_H
