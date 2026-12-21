/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * utils.h - Asynchronous byte transfers for readers and writers.
 * Transfers keep at most one outstanding child operation.
 */

#ifndef XPP_IO_UTIL_H
#define XPP_IO_UTIL_H

#include <sys/types.h>

#if __cplusplus >= 202002L
#include <concepts>
#endif
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

namespace xpp {
namespace io {

#if XPP_HAS_COROUTINES
/**
 * @brief Concept: R has read(void*, size_t) returning Promise<ssize_t>.
 *
 * Satisfied by TcpStream, fs::File (cursor mode), and user-defined
 * types matching the signature. Used as a template constraint to
 * produce clear compile-time errors when the type is wrong.
 */
template <class R>
concept AsyncReader = requires(R &r, void *buf, size_t len) {
  { r.read(buf, len) } -> std::same_as<Promise<ssize_t>>;
};

/**
 * @brief Concept: W has write(const void*, size_t) returning Promise<ssize_t>.
 */
template <class W>
concept AsyncWriter = requires(W &w, const void *buf, size_t len) {
  { w.write(buf, len) } -> std::same_as<Promise<ssize_t>>;
};

/** @brief Concept: T satisfies both AsyncReader and AsyncWriter. */
template <class T>
concept AsyncReadWriter = AsyncReader<T> && AsyncWriter<T>;

#endif

namespace _ {

constexpr size_t kBufSize = 8192;

template <class T, class Node, class... Args> Promise<T> operation(Args &&...args) {
  return Promise<T>(xpp::_::OwnPromiseNode<T>(
    xpp::_::promise::allocate<Node>(nullptr, std::forward<Args>(args)...)));
}

// A wake can come from a sibling in all() or race(). Keep the pending
// child across unrelated polls and start each read or write only once.
class PendingIo {
public:
  template <class R>
  Option<ssize_t> read(const PromiseContext &cx, R &reader, void *dst, size_t len) {
    if (yield_if_busy(cx)) return none;
    if (!m_node)
      m_node =
        xpp::_::_extract_node(reader.read(dst, len), "I/O operation returned an empty promise");
    return poll(cx, len);
  }

  template <class W>
  Option<ssize_t> write(const PromiseContext &cx, W &writer, const void *src, size_t len) {
    if (yield_if_busy(cx)) return none;
    if (!m_node)
      m_node =
        xpp::_::_extract_node(writer.write(src, len), "I/O operation returned an empty promise");
    return poll(cx, len);
  }

  // The caller owns the offset. A buffered writer keeps it across a
  // cancelled flush, whereas write_all owns it for just one operation.
  template <class W>
  Option<Result<void>> write_all(const PromiseContext &cx, W &writer, const uint8_t *src,
                                 size_t len, size_t &pos) {
    while (pos < len) {
      auto n = write(cx, writer, src + pos, len - pos);
      if (!n) return none;
      if (n.unwrap() == 0) return Result<void>(err, Error(ErrorKind::WriteZero));
      if (n.unwrap() < 0) return Result<void>(err, Error(ErrorKind::Other));
      pos += static_cast<size_t>(n.unwrap());
    }
    return Result<void>(ok);
  }

private:
  // Even a copy from repeat() to sink() must give the scheduler a turn
  // to run other tasks and deliver cancellation.
  bool yield_if_busy(const PromiseContext &cx) {
    if (m_completed < 64) return false;
    m_completed = 0;
    cx.waker().wake();
    return true;
  }

  Option<ssize_t> poll(const PromiseContext &cx, size_t len) {
    auto n = m_node->poll(cx);
    if (n) {
      ++m_completed;
      m_node.reset();
      if (n.unwrap() > 0 && static_cast<size_t>(n.unwrap()) > len)
        throw std::logic_error("I/O operation exceeded the requested byte count");
    } else {
      m_completed = 0;
    }
    return n;
  }

  xpp::_::OwnPromiseNode<ssize_t> m_node;
  unsigned                        m_completed = 0;
};

struct Buffer {
  uint8_t data[kBufSize];
  size_t  pos = 0;
  size_t  end = 0;

  template <class W> bool flush(const PromiseContext &cx, PendingIo &pending, W &writer) {
    auto result = pending.write_all(cx, writer, data, end, pos);
    if (!result) return false;
    if (result.unwrap().is_err()) throw std::runtime_error(result.unwrap().unwrap_err().message());
    pos = end = 0;
    return true;
  }
};

template <class R> struct ReadExact final : xpp::_::PromiseNode<Result<void>> {
  ReadExact(R &reader, void *dst, size_t len)
      : reader(reader), dst(static_cast<uint8_t *>(dst)), len(len) {}

  Option<Result<void>> poll(const PromiseContext &cx) override {
    while (pos < len) {
      auto n = pending.read(cx, reader, dst + pos, len - pos);
      if (!n) return none;
      if (n.unwrap() == 0)
        return Result<void>(err, Error(pos ? ErrorKind::UnexpectedEof : ErrorKind::EndOfStream));
      if (n.unwrap() < 0) return Result<void>(err, Error(ErrorKind::Other));
      pos += static_cast<size_t>(n.unwrap());
    }
    return Result<void>(ok);
  }

  R        &reader;
  uint8_t  *dst;
  size_t    len;
  size_t    pos = 0;
  PendingIo pending;
};

template <class W> struct WriteAll final : xpp::_::PromiseNode<Result<void>> {
  WriteAll(W &writer, const void *src, size_t len)
      : writer(writer), src(static_cast<const uint8_t *>(src)), len(len) {}

  Option<Result<void>> poll(const PromiseContext &cx) override {
    return pending.write_all(cx, writer, src, len, pos);
  }

  W             &writer;
  const uint8_t *src;
  size_t         len;
  size_t         pos = 0;
  PendingIo      pending;
};

// Buffered readers and writers share storage with their pending operations.
// Release the slot before invoking the next continuation, or on cancellation.
template <class Inner, class Pointer> struct BufferedIo final : xpp::_::PromiseNode<ssize_t> {
  BufferedIo(const Arc<Inner> &inner, Pointer data, size_t len)
      : inner(inner), data(data), len(len) {}

  ~BufferedIo() {
    if (inner->active == this) inner->active = nullptr;
  }

  Option<ssize_t> poll(const PromiseContext &cx) override {
    if (inner->active && inner->active != this)
      throw std::logic_error("another buffered I/O operation is pending");
    inner->active = this;
    auto n        = inner->transfer(cx, pending, data, len);
    if (n) inner->active = nullptr;
    return n;
  }

  Arc<Inner> inner;
  Pointer    data;
  size_t     len;
  PendingIo  pending;
};

template <class R> struct ReadAll final : xpp::_::PromiseNode<Vec<uint8_t>> {
  explicit ReadAll(R &reader) : reader(reader) {}

  Option<Vec<uint8_t>> poll(const PromiseContext &cx) override {
    while (true) {
      auto n = pending.read(cx, reader, data, sizeof(data));
      if (!n) return none;
      if (n.unwrap() <= 0) return std::move(result);
      for (ssize_t i = 0; i < n.unwrap(); ++i)
        result.push(data[i]);
    }
  }

  R           &reader;
  Vec<uint8_t> result;
  uint8_t      data[kBufSize];
  PendingIo    pending;
};

template <class R, class W> struct Copy final : xpp::_::PromiseNode<void> {
  Copy(R &reader, W &writer) : reader(reader), writer(writer) {}

  Option<Void> poll(const PromiseContext &cx) override {
    while (buffer.flush(cx, pending, writer)) {
      auto n = pending.read(cx, reader, buffer.data, sizeof(buffer.data));
      if (!n) return none;
      if (n.unwrap() == 0) return Void{};
      if (n.unwrap() < 0) {
        char message[64];
        std::snprintf(message, sizeof(message), "copy read failed (%lld)",
                      static_cast<long long>(n.unwrap()));
        throw std::runtime_error(message);
      }
      buffer.end = static_cast<size_t>(n.unwrap());
    }
    return none;
  }

  R        &reader;
  W        &writer;
  Buffer    buffer;
  PendingIo pending;
};

} // namespace _

/// Fill a borrowed buffer, retrying short reads. EOF before the first byte
/// returns EndOfStream, EOF partway through returns UnexpectedEof.
/// Keep the reader and buffer alive until completion or drop.
template <class R>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R>
#endif
Promise<Result<void>> read_exact(R &reader, void *dst, size_t len) {
  if (!len) return xpp::resolve(Result<void>(ok));
  if (!dst) return xpp::resolve(Result<void>(err, Error(ErrorKind::InvalidInput)));
  return _::operation<Result<void>, _::ReadExact<R>>(reader, dst, len);
}

/// Write a borrowed buffer, retrying short writes without flushing. Keep
/// the writer and source alive until completion or drop. A zero write fails.
template <class W>
#if XPP_HAS_COROUTINES
  requires AsyncWriter<W>
#endif
Promise<Result<void>> write_all(W &writer, const void *src, size_t len) {
  if (!len) return xpp::resolve(Result<void>(ok));
  if (!src) return xpp::resolve(Result<void>(err, Error(ErrorKind::InvalidInput)));
  return _::operation<Result<void>, _::WriteAll<W>>(writer, src, len);
}

/// Collect bytes until EOF or a negative read. The reader must outlive the promise.
template <class R>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R>
#endif
Promise<Vec<uint8_t>> read_all(R &reader) {
  return _::operation<Vec<uint8_t>, _::ReadAll<R>>(reader);
}

/// Copy until EOF, retrying short writes. A negative read or a nonpositive
/// write throws std::runtime_error. Both endpoints are borrowed until completion.
template <class R, class W>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R> && AsyncWriter<W>
#endif
Promise<void> copy(R &reader, W &writer) {
  return _::operation<void, _::Copy<R, W>>(reader, writer);
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_UTIL_H
