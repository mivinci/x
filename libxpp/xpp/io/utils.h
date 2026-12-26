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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

namespace xpp {
namespace io {

namespace _ {

// Legacy custom endpoints only supply a signed count. The callback may run
// on a different thread, so errno cannot be recovered from a negative value.
inline Promise<Result<size_t>> transfer_result(Promise<ssize_t> pending) {
  return pending.then([](ssize_t n) -> Result<size_t> {
    if (n < 0) return err(Error(ErrorKind::Other));
    return ok(static_cast<size_t>(n));
  });
}

inline Promise<Result<size_t>> transfer_result(Promise<Result<size_t>> pending) {
  return pending;
}

inline Promise<Result<void>> flush_result(Promise<void> pending) {
  return pending.then([] { return Result<void>(ok); });
}

inline Promise<Result<void>> flush_result(Promise<Result<void>> pending) {
  return pending;
}

} // namespace _

#if XPP_HAS_COROUTINES
/// A native reader returns Promise<Result<size_t>>. Accept signed legacy counts too.
template <class R>
concept AsyncReader =
  requires(R &r, void *buf, size_t len) { _::transfer_result(r.read(buf, len)); };

/// A native writer returns Promise<Result<size_t>>.
template <class W>
concept AsyncWriter =
  requires(W &w, const void *buf, size_t len) { _::transfer_result(w.write(buf, len)); };

/** @brief Concept: T satisfies both AsyncReader and AsyncWriter. */
template <class T>
concept AsyncReadWriter = AsyncReader<T> && AsyncWriter<T>;

#endif

namespace _ {

constexpr size_t kBufSize = 8192;

struct IgnoreProgress {
  void operator()(uint64_t) const {}
};

template <class T, class Node, class... Args> Promise<T> operation(Args &&...args) {
  return Promise<T>(xpp::_::OwnPromiseNode<T>(
    xpp::_::promise::allocate<Node>(nullptr, std::forward<Args>(args)...)));
}

// A wake can come from a sibling in all() or race(). Keep the pending
// child across unrelated polls and start each read or write only once.
class PendingIo {
public:
  template <class R>
  Option<Result<size_t>> read(const PromiseContext &cx, R &reader, void *dst, size_t len) {
    if (yield_if_busy(cx)) return none;
    if (!m_node)
      m_node = xpp::_::_extract_node(transfer_result(reader.read(dst, len)),
                                     "I/O operation returned an empty promise");
    return poll(cx, len);
  }

  template <class W>
  Option<Result<size_t>> write(const PromiseContext &cx, W &writer, const void *src, size_t len) {
    if (yield_if_busy(cx)) return none;
    if (!m_node)
      m_node = xpp::_::_extract_node(transfer_result(writer.write(src, len)),
                                     "I/O operation returned an empty promise");
    return poll(cx, len);
  }

  // The caller owns the offset. A buffered writer keeps it across a
  // cancelled flush, whereas write_all owns it for just one operation.
  template <class W, class Progress = IgnoreProgress>
  Option<Result<void>> write_all(const PromiseContext &cx, W &writer, const uint8_t *src,
                                 size_t len, size_t &pos, Progress &&written = Progress{}) {
    while (pos < len) {
      auto n = write(cx, writer, src + pos, len - pos);
      if (!n) return none;
      auto &count = n.unwrap();
      if (!count) return Result<void>(err, count.unwrap_err());
      if (!*count) return Result<void>(err, Error(ErrorKind::WriteZero));
      pos += *count;
      written(*count);
    }
    return Result<void>(ok);
  }

private:
  // Even a copy from repeat() to sink() must give the scheduler a turn
  // to run other tasks and deliver cancellation.
  bool yield_if_busy(const PromiseContext &cx) {
    if (!cx.has_budget()) return true;
    if (m_completed < 64) return false;
    m_completed = 0;
    cx.reschedule();
    return true;
  }

  Option<Result<size_t>> poll(const PromiseContext &cx, size_t len) {
    unsigned before = cx.remaining_budget();
    auto n = m_node->poll(cx);
    if (n) {
      cx.completed(before);
      ++m_completed;
      m_node.reset();
      if (n.unwrap() && *n.unwrap() > len)
        XPP_THROW_AS(std::logic_error, "I/O operation exceeded the requested byte count");
    } else {
      m_completed = 0;
    }
    return n;
  }

  xpp::_::OwnPromiseNode<Result<size_t>> m_node;
  unsigned                               m_completed = 0;
};

template <size_t Capacity> struct TransferBuffer {
  uint8_t data[Capacity];
  size_t  pos = 0;
  size_t  end = 0;

  template <class W, class Progress = IgnoreProgress>
  Option<Result<void>> flush(const PromiseContext &cx, PendingIo &pending, W &writer,
                             Progress &&written = Progress{}) {
    auto result = pending.write_all(cx, writer, data, end, pos, written);
    if (result && result.unwrap().is_ok()) pos = end = 0;
    return result;
  }
};

using Buffer = TransferBuffer<kBufSize>;

template <class R> struct ReadExact final : xpp::_::PromiseNode<Result<void>> {
  ReadExact(R &reader, void *dst, size_t len)
      : reader(reader), dst(static_cast<uint8_t *>(dst)), len(len) {}

  Option<Result<void>> poll(const PromiseContext &cx) override {
    while (pos < len) {
      auto n = pending.read(cx, reader, dst + pos, len - pos);
      if (!n) return none;
      auto &count = n.unwrap();
      if (!count) return Result<void>(err, count.unwrap_err());
      if (!*count)
        return Result<void>(err, Error(pos ? ErrorKind::UnexpectedEof : ErrorKind::EndOfStream));
      pos += *count;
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
template <class Inner, class Pointer>
struct BufferedIo final : xpp::_::PromiseNode<Result<size_t>> {
  BufferedIo(const Arc<Inner> &inner, Pointer data, size_t len)
      : inner(inner), data(data), len(len) {}

  ~BufferedIo() {
    if (inner->active == this) inner->active = nullptr;
  }

  Option<Result<size_t>> poll(const PromiseContext &cx) override {
    if (inner->active && inner->active != this)
      XPP_THROW_AS(std::logic_error, "another buffered I/O operation is pending");
    if (len && !data) return Result<size_t>(err, Error(ErrorKind::InvalidInput));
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

// The source must be independent of the destination since reserve can move it.
inline bool append_bytes(Vec<uint8_t> &result, const uint8_t *data, size_t len) {
  if (!len) return true;
  const size_t start = result.len();
  if (len > SIZE_MAX - start) return false;
  const size_t end = start + len;
  if (end > result.capacity()) {
    // Doubling capacity keeps short reads at frame boundaries from shifting
    // each growth point and forcing a full copy just before the final byte.
    size_t target = result.capacity() ? result.capacity() : 1;
    while (target < end && target <= SIZE_MAX / 2)
      target *= 2;
    if (target < end) target = end;
    if (result.try_reserve(target - start).is_err()) return false;
  }
  result.resize(end, 0);
  std::memcpy(result.data() + start, data, len);
  return true;
}

template <class R> struct ReadAll final : xpp::_::PromiseNode<Result<Vec<uint8_t>>> {
  explicit ReadAll(R &reader) : reader(reader) {}

  Option<Result<Vec<uint8_t>>> poll(const PromiseContext &cx) override {
    while (true) {
      auto n = pending.read(cx, reader, data, sizeof(data));
      if (!n) return none;
      auto &count = n.unwrap();
      if (!count) return Result<Vec<uint8_t>>(err, count.unwrap_err());
      if (!*count) return Result<Vec<uint8_t>>(ok, std::move(result));
      if (!append_bytes(result, data, *count))
        return Result<Vec<uint8_t>>(err, Error::from_xerrno(xErrno_NoMemory));
    }
  }

  R           &reader;
  Vec<uint8_t> result;
  uint8_t      data[kBufSize];
  PendingIo    pending;
};

struct WholeStream : IgnoreProgress {
  using Output = Result<void>;
  size_t request(size_t capacity) const {
    return capacity;
  }
  Output finish() const {
    return ok;
  }
};

template <class Progress> struct CountedStream {
  using Output = Result<uint64_t>;

  template <class F>
  CountedStream(uint64_t limit, F &&fn) : limit(limit), progress(std::forward<F>(fn)) {}

  size_t request(size_t capacity) const {
    const uint64_t remaining = limit - total;
    return remaining < capacity ? static_cast<size_t>(remaining) : capacity;
  }

  void operator()(size_t written) {
    total += written;
    progress(total);
  }

  Output finish() const {
    return ok(total);
  }

  uint64_t limit;
  uint64_t total = 0;
  Progress progress;
};

template <class R, class W, size_t Capacity, class Stream = WholeStream>
struct Copy final : xpp::_::PromiseNode<typename Stream::Output> {
  using Output = typename Stream::Output;
  template <class... Args>
  Copy(R &reader, W &writer, Args &&...args)
      : reader(reader), writer(writer), stream(std::forward<Args>(args)...) {}

  Option<Output> poll(const PromiseContext &cx) override {
    while (true) {
      auto flushed = buffer.flush(cx, pending, writer, stream);
      if (!flushed) return none;
      if (!flushed.unwrap()) return Output(err, flushed.unwrap().unwrap_err());
      // At the limit probe a single byte. Only a real EOF confirms that
      // the complete stream fit. Never forward the extra byte.
      const auto want = stream.request(Capacity);
      auto       n    = pending.read(cx, reader, buffer.data, want ? want : 1);
      if (!n) return none;
      auto &count = n.unwrap();
      if (!count) return Output(err, count.unwrap_err());
      if (!*count) return stream.finish();
      if (!want) return Output(err, Error(ErrorKind::LimitExceeded));
      buffer.end = *count;
    }
  }

  R                       &reader;
  W                       &writer;
  Stream                   stream;
  TransferBuffer<Capacity> buffer;
  PendingIo                pending;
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

/// Collect bytes through EOF. A failed read returns Err even after partial progress.
template <class R>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R>
#endif
Promise<Result<Vec<uint8_t>>> read_all(R &reader) {
  return _::operation<Result<Vec<uint8_t>>, _::ReadAll<R>>(reader);
}

/// Copy until EOF, retrying short writes. The promise owns the scratch
/// buffer and borrows both endpoints. Flush buffered writers separately.
template <size_t Capacity, class R, class W>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R> && AsyncWriter<W>
#endif
Promise<Result<void>> copy(R &reader, W &writer) {
  static_assert(Capacity > 0, "copy requires a nonempty buffer");
  return _::operation<Result<void>, _::Copy<R, W, Capacity>>(reader, writer);
}

/// The default 8 KiB buffer also applies to explicit copy<Reader, Writer> calls.
template <class R, class W>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R> && AsyncWriter<W>
#endif
Promise<Result<void>> copy(R &reader, W &writer) {
  return copy<_::kBufSize>(reader, writer);
}

/// Copy through EOF and return the total accepted by the writer. Progress
/// receives the cumulative count after each successful write. A size limit
/// permits exactly max_bytes and consumes at most one excess byte on error.
template <size_t Capacity = _::kBufSize, class R, class W, class Progress = _::IgnoreProgress>
#if XPP_HAS_COROUTINES
  requires AsyncReader<R> && AsyncWriter<W>
#endif
Promise<Result<uint64_t>> copy_counted(R &reader, W &writer, uint64_t max_bytes = UINT64_MAX,
                                       Progress &&progress = Progress{}) {
  static_assert(Capacity > 0, "copy_counted requires a nonempty buffer");
  using Stream = _::CountedStream<typename std::decay<Progress>::type>;
  return _::operation<Result<uint64_t>, _::Copy<R, W, Capacity, Stream>>(
    reader, writer, max_bytes, std::forward<Progress>(progress));
}

} // namespace io
} // namespace xpp

#endif // XPP_IO_UTIL_H
