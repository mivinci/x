/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * body.h - xpp::http::Body: HTTP message body.
 *
 * A body is empty, a single Bytes, a channel, or a pull-based chunk stream.
 *
 * Satisfies the AsyncReader concept: read(void*, size_t) → Promise<io::Result<size_t>>.
 * Empty returns Ok(0) immediately. Once slices the stored bytes.
 * Channel drains buffered chunks first, then awaits the receiver.
 *   - If a chunk is larger than the requested buffer, only len bytes are
 *     copied out and the remainder is kept in m_pending for the next read.
 *   - channel close reports EOF or a recorded transfer failure.
 *
 * Convenience aggregators:
 *   bytes() → Promise<Result<Bytes>>   — collect complete chunks into Bytes
 *   text()  → Promise<Result<String>> — bytes() + Bytes::to_string
 *
 * Mirrors hyper::Body. C++11-compatible. Header-only.
 */

#ifndef XPP_HTTP_BODY_H
#define XPP_HTTP_BODY_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/enum.h>
#include <xpp/http/callback.h>
#include <xpp/http/error.h>
#include <xpp/http/trailers.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>


namespace xpp {
namespace http {

class Body;

namespace _ {
struct BodyChunks;
struct SendResult;
struct StreamResponse;

// Store uncommon resources out of line. A regular body costs one null pointer
// and pays no allocation or virtual call when the response ends.
struct BodyGuard {
  using Owner = Own<BodyGuard, xpp::_::PromiseNodeAllocator>;
  explicit BodyGuard(Owner previous) : previous(std::move(previous)) {}
  virtual ~BodyGuard() = default;
  Owner previous;
};

template <class T> struct Held final : BodyGuard {
  Held(Owner previous, T value) : BodyGuard(std::move(previous)), value(std::move(value)) {}
  T value;
};

// The HTTP parser often delivers the entire body before its first poll.
// Hold one chunk inline and open the bounded queue only for a second
// chunk or a reader that starts before EOF.
struct IncomingBody {
  void open_channel() {
    auto channel = sync::mpsc::channel<Bytes>(256);
    tx           = std::move(channel.first);
    rx           = std::move(channel.second);
    if (!first.empty()) tx.unwrap().try_send(std::move(first)).unwrap();
  }

  xpp::Result<Void, sync::mpsc::TrySendError<Bytes>> push(Bytes chunk) {
    if (!tx) {
      if (first.empty()) {
        first = std::move(chunk);
        return ok(Void{});
      }
      open_channel();
    }
    return tx.unwrap().try_send(std::move(chunk));
  }

  Body take_body();

  void finish() {
    finished = true;
    tx       = none;
  }

  Arc<Option<Error>>                  error = Arc<Option<Error>>::make();
  Bytes                               first;
  Option<sync::mpsc::Sender<Bytes>>   tx;
  Option<sync::mpsc::Receiver<Bytes>> rx;
  bool                                finished = false;
};

// One consumer owns the transfer, first the send promise and then the
// response body. A drop can happen on any thread, including inside an
// I/O callback. Only dispatch cancellation on the producer's loop.
struct BodyProducer : xpp::_::ReadyTask {
  enum State {
    Active,
    Cancelled,
    Done
  };

  BodyProducer(xpp::_::LoopRef owner, void (*cancel)(void *), void *arg)
      : owner(std::move(owner)), cancel(cancel), arg(arg) {
    dispatch = [](xpp::_::ReadyTask *task, bool closing) {
      auto *self       = static_cast<BodyProducer *>(task);
      auto  keep_alive = self->queued.take();
      if (!closing && self->state.load(std::memory_order_acquire) == Cancelled)
        self->cancel(self->arg);
    };
  }

  xpp::_::LoopRef owner;
  void (*cancel)(void *);
  void                     *arg;
  std::atomic<State>        state{Active};
  Option<Arc<BodyProducer>> queued;
  // A different executor may poll the response as soon as headers
  // arrive, including between the on_response and on_data callbacks.
  sys::_::Mutex mutex;
  IncomingBody  input;
  Option<Trailers> trailers;
};

struct BodyConsumer {
  explicit BodyConsumer(Arc<BodyProducer> producer) : producer(std::move(producer)) {}
  BodyConsumer(BodyConsumer &&) noexcept = default;
  ~BodyConsumer() {
    if (!producer) return;
    auto expected = BodyProducer::Active;
    if (!producer->state.compare_exchange_strong(expected, BodyProducer::Cancelled)) return;
    producer->queued = producer;
    if (!producer->owner->enqueue(producer.get())) producer->queued = none;
  }
  Arc<BodyProducer> producer;
};
} // namespace _

/**
 * @brief HTTP message body. Empty / Once / Channel / Stream.
 *
 * @code
 *   // From a static buffer
 *   Body b = Body::from(Bytes::from("hello"));
 *
 *   // From a streaming source (e.g. xHttpClient on_data callback)
 *   auto channel = sync::mpsc::channel<Bytes>(64);
 *   Body stream = Body::from_channel(std::move(channel.second));
 *   channel.first.try_send(Bytes::from("chunk")).unwrap();
 *   channel.first.close();
 *
 *   // Read it
 *   char  buf[1024];
 *   auto n = stream.read(buf, sizeof(buf)).await();
 *   // Ok(0) means EOF for a nonempty buffer.
 *
 *   // Consume the separate static body as UTF-8 text
 *   String text = b.text().await().unwrap();
 * @endcode
 */
class Body {
public:
  /** @brief Construct an empty body (EOF on first read). */
  Body()                        = default;
  Body(const Body &)            = delete;
  Body &operator=(const Body &) = delete;

  /* ── Factories ─────────────────────────────────────────────────── */

  /** @brief Empty body. read() returns Ok(0) immediately. */
  static Body empty() {
    return Body();
  }

  /** @brief A body holding a single Bytes buffer. Read drains it. */
  static Body from(Bytes bytes) {
    if (bytes.size() == 0) return Body();
    Body b;
    b.m_storage = xpp::some(Storage(std::move(bytes)));
    return b;
  }

  /** @brief Convenience: take ownership of a Vec<uint8_t>. */
  static Body from(Vec<uint8_t> bytes) {
    return from(Bytes::from(std::move(bytes)));
  }

  /** @brief Convenience: from a UTF-8 String. */
  static Body from(String text) {
    return from(Bytes::from(std::move(text)));
  }

  /** @brief Convenience: from a C string (no trailing NUL). */
  static Body from(const char *text) {
    return from(Bytes::from(text));
  }

  /**
   * @brief A streaming body fed by an mpsc::Receiver<Bytes>.
   *
   * Empty chunks free a slot like any other chunk. When the channel closes
   * (recv() returns None), read() returns Ok(0) for EOF or Err on transfer failure.
   *
   * @param rx Receiver moved into the body.
   * @param on_drain Optional callback invoked on the reader's thread
   *        each time a chunk is removed, including an empty chunk.
   * @param xfer_error Optional shared error written by the transfer
   *        owner before closing the channel. If the transfer failed,
   *        the reader reports the error after draining buffered data.
   * @param initial Optional bytes delivered before the first channel item.
   * @return A body that owns the receiver.
   */
  static Body from_channel(sync::mpsc::Receiver<Bytes> rx, Callback<void()> on_drain = {},
                           Arc<Option<Error>> xfer_error = Arc<Option<Error>>::make(),
                           Bytes              initial    = {}) {
    Body b;
    b.m_pending    = std::move(initial);
    b.m_on_drain   = std::move(on_drain);
    b.m_xfer_error = std::move(xfer_error);
    b.m_storage    = xpp::some(Storage(std::move(rx)));
    return b;
  }

  /// Pull bytes on the reader's task as transport capacity becomes available.
  /// Dropping the body releases the stream and any pending producer operation.
  /// A server writer blocked mid-chunk aborts the stream at write_deadline_ns
  /// (absolute runtime clock). The producer owns timeouts between chunks.
  static Body from_stream(Stream<Result<Bytes>> stream, uint64_t write_deadline_ns = UINT64_MAX) {
    Body b;
    b.m_storage = Storage(Source{xpp::_::StreamAccess::take(stream), write_deadline_ns});
    return b;
  }

  ~Body() = default; // Enum + Option handle destruction

  /* ── Move constructor / assignment ──────────────────────────────── */

  Body(Body &&) noexcept            = default;
  Body &operator=(Body &&) noexcept = default;

  /// Keep a resource such as a stream permit until the reader consumes
  /// the body, observes a transfer error, or drops it. Destruction runs on
  /// the consumer's thread. An already empty body releases immediately.
  template <class T> void hold(T resource) {
    if (remaining_size().unwrap_or(1) == 0) return;
    m_guard.reset(
      xpp::_::promise::allocate<_::Held<T>>(nullptr, std::move(m_guard), std::move(resource)));
  }

  /* ── AsyncReader concept ──────────────────────────────────────── */

  /**
   * @brief Read up to @p len bytes into @p buf.
   *
   * Returns a Promise<io::Result<size_t>>:
   *   - Ok(n) reports the number of bytes copied into @p buf.
   *   - Ok(0) indicates an empty destination or EOF.
   *   - Err reports an invalid destination or a failed transfer.
   *
   * The promise may be Pending if the Channel has no buffered chunk yet;
   * the calling fiber/coroutine is suspended until a chunk arrives or
   * the sender closes the channel.
   *
   * The first poll starts the read. Dropping an unpolled read leaves the
   * body and destination untouched. Keep both alive and in place until
   * completion or cancellation. bytes() and text() take ownership instead.
   */
  Promise<io::Result<size_t>> read(void *buf, size_t len);

  /**
   * @brief Consume this body as a stream of buffered chunks.
   *
   * Emits the unread portion of a Once body or pending slice, then each
   * nonempty channel chunk in order. Empty chunks are skipped and still
   * invoke the drain callback. A transfer failure is emitted once after
   * buffered data, followed by permanent EOF. Dropping a pending stream
   * read detaches the receiver wait without losing body progress.
   */
  Stream<Result<Bytes>> into_stream() &&;

  /* ── Convenience aggregators ─────────────────────────────────── */

  /**
   * @brief Consume the entire body into a single Bytes.
   *
   * Drains whole chunks and returns the recorded body error on failure.
   *
   * After this call, the Body is consumed (reads will return 0).
   */
  Promise<http::Result<Bytes>> bytes();

  /**
   * @brief Consume the entire body and decode as UTF-8.
   *
   * Returns Err(Error{Kind::Body, ...}) if the body is not valid UTF-8.
   */
  Promise<http::Result<String>> text() {
    return bytes().and_then([](Bytes b) {
      return b.to_string().map_err([](Utf8Error) {
        return Error(Error::Kind::Body, String::from_utf8("invalid UTF-8 in body").unwrap());
      });
    });
  }

  /* ── Observers ─────────────────────────────────────────────────── */

  /** @brief True if the body has no data (Empty kind or exhausted). */
  bool is_empty() const noexcept {
    return m_storage.is_none();
  }

  /** @brief True for a streaming source, including a completed channel. */
  bool is_channel() const noexcept {
    XPP_IF_SOME(source, m_storage) {
      return !source->is<Bytes>();
    }
    return false;
  }

  /// Exact unread bytes when the complete body is available locally.
  /// A live receiver or a recorded transfer error still requires a read.
  Option<size_t> remaining_size() const noexcept {
    XPP_IF_SOME(source, m_storage) {
      if (source->is<Bytes>()) return source->get<Bytes>().size();
      if (source->is<ClosedChannel>() && !transfer_error()) return m_pending.size();
      return none;
    }
    return size_t{0};
  }

  /**
   * @brief Take the stored bytes of a Once body, leaving the Body empty.
   *
   * Returns an empty Bytes for an Empty body, and an empty Bytes for a
   * Channel body (which must be drained asynchronously via read()/bytes()).
   * Used by Client::send to feed the protocol encoder on the connection's loop.
   */
  Bytes into_once_bytes() noexcept {
    if (m_storage.is_none()) return Bytes();
    Storage &s = m_storage.unwrap();
    if (!s.is<Bytes>()) return Bytes();
    Bytes b   = std::move(s.get<Bytes>());
    m_storage = none;
    auto release = std::move(m_guard);
    return b;
  }

private:
  friend struct _::IncomingBody;
  friend struct _::BodyChunks;
  friend struct _::SendResult;
  friend struct _::StreamResponse;
  friend class ReverseProxy;

  // An incoming body may reach EOF before the reader starts. Preserve
  // channel semantics for forwarding, partial reads and into_once_bytes().
  struct ClosedChannel {};
  struct Source {
    xpp::_::StreamInput<Result<Bytes>> input;
    uint64_t                           write_deadline_ns;
  };
  using Storage = Enum<Bytes, sync::mpsc::Receiver<Bytes>, ClosedChannel, Source>;

  static Body closed_channel(Bytes remaining, Arc<Option<Error>> error) {
    Body body;
    body.m_storage    = xpp::some(Storage(ClosedChannel{}));
    body.m_pending    = std::move(remaining);
    body.m_xfer_error = std::move(error);
    return body;
  }

  // The parser may have supplied exactly one contiguous chunk and EOF
  // before the proxy ran. Only then can the next hop use a known length
  // without reading ahead or losing an outstanding transfer error.
  void prefer_buffered() {
    if (!m_storage || !m_storage.unwrap().is<ClosedChannel>() || transfer_error()) return;
    m_storage = none;
    if (!m_pending.empty()) m_storage = some(Storage(std::move(m_pending)));
    m_consumer   = none;
    m_xfer_error = none;
  }

  _::BodyGuard::Owner m_guard;
  // None is an empty or consumed body.
  Option<Storage>         m_storage;
  Option<_::BodyConsumer> m_consumer;

  // Backpressure hook: fired after each successful recv (see from_channel).
  Callback<void()> m_on_drain;

  // The producer writes this before closing the channel.
  Option<Arc<Option<Error>>> m_xfer_error;
  Bytes                      m_pending;

  const Error *transfer_error() const noexcept {
    const auto *recorded = m_xfer_error.as_deref();
    if (!recorded) return nullptr;
    XPP_IF_SOME(error, *recorded) {
      return error;
    }
    return nullptr;
  }

  io::Result<size_t> channel_eof() noexcept {
    // A permit can wake another consumer. Detach it before running any
    // destructor and finish reading the transfer state before that wake.
    auto release = std::move(m_guard);
    if (auto *error = transfer_error())
      return xpp::err(
        io::Error(error->is_timeout() ? io::ErrorKind::TimedOut : io::ErrorKind::Other));
    return xpp::ok(size_t{0});
  }

  using PendingChunk = xpp::_::OwnPromiseNode<Option<Bytes>>;

  const Source *stream_source() const noexcept {
    XPP_IF_SOME(storage, m_storage) {
      if (storage->is<Source>()) return &storage->get<Source>();
    }
    return nullptr;
  }

  void detach_source() {
    const auto *source = stream_source();
    if (source && source->input) source->input->detach();
  }

  xpp::_::StreamStep<Result<Bytes>> poll_source(Source &source, const PromiseContext &cx,
                                                xpp::_::StreamBudget &budget) {
    while (source.input) {
      auto next = source.input->poll_next(cx, budget);
      if (!next) return none;
      XPP_IF_SOME(item, next.unwrap()) {
        XPP_IF_OK(chunk, *item) {
          if (chunk->empty()) continue;
        }
        else {
          auto release = std::move(m_guard);
          m_storage    = none;
        }
        return next;
      }
      break;
    }
    auto release = std::move(m_guard);
    m_storage    = none;
    return Option<Result<Bytes>>(none);
  }

  // Both read() and into_stream() remove a chunk only on a successful
  // receive. Even an empty chunk frees one slot in the producer's queue.
  xpp::_::StreamStep<Bytes> poll_channel(const PromiseContext &cx, PendingChunk &pending) {
    if (!pending) {
      auto &rx = m_storage.unwrap().get<sync::mpsc::Receiver<Bytes>>();
      pending  = xpp::_::_extract_node(rx.recv());
    }
    auto next = pending->poll(cx);
    if (!next) return none;
    pending.reset();
    if (!next.unwrap())
      m_storage = xpp::some(Storage(ClosedChannel{}));
    else if (m_on_drain)
      m_on_drain();
    return next;
  }

  /// Copy up to @p len bytes from a Once body, advancing its cursor.
  size_t read_once(Bytes &once, void *buf, size_t len) noexcept {
    size_t n = once.size() < len ? once.size() : len;
    if (n == 0) {
      m_storage = none;
      return 0;
    }
    std::memcpy(buf, once.data(), n);
    once = once.slice_from(n);
    if (once.size() == 0) {
      m_storage    = none;
      auto release = std::move(m_guard);
    }
    return n;
  }

  /// Drain leftover bytes from a chunk larger than the read buffer.
  size_t drain_pending(void *buf, size_t len) noexcept {
    size_t n = m_pending.size() < len ? m_pending.size() : len;
    std::memcpy(buf, m_pending.data(), n);
    m_pending = m_pending.slice_from(n);
    return n;
  }

  /// Copy up to @p len bytes from a received chunk, stashing the rest.
  size_t take_chunk(const Bytes &chunk, void *buf, size_t len) noexcept {
    size_t n = chunk.size() < len ? chunk.size() : len;
    std::memcpy(buf, chunk.data(), n);
    if (n < chunk.size()) m_pending = chunk.slice_from(n);
    return n;
  }
};

inline Body _::IncomingBody::take_body() {
  if (!rx) {
    if (finished) return Body::closed_channel(std::move(first), error);
    open_channel();
  }
  return Body::from_channel(std::move(rx).unwrap(), {}, error);
}

inline Promise<io::Result<size_t>> Body::read(void *buf, size_t len) {
  using Count = io::Result<size_t>;
  if (len && !buf) return xpp::resolve(Count(err, io::Error(io::ErrorKind::InvalidInput)));
  if (!len || !m_storage) return xpp::resolve(Count(ok, 0));

  struct Read final : xpp::_::PromiseNode<Count> {
    Read(Body &body, void *buf, size_t len) : body(body), buf(buf), len(len) {}
    ~Read() override {
      if (waiting) body.detach_source();
    }

    Option<Count> poll(const PromiseContext &cx) override {
      if (!body.m_storage) return Count(ok, 0);
      auto &source = body.m_storage.unwrap();
      if (source.is<Bytes>()) return Count(ok, body.read_once(source.get<Bytes>(), buf, len));
      if (body.m_pending.size()) return Count(ok, body.drain_pending(buf, len));
      if (source.is<ClosedChannel>()) return body.channel_eof();
      if (source.is<Source>()) {
        waiting   = true;
        auto next = body.poll_source(source.get<Source>(), cx, budget);
        if (!next) return none;
        waiting = false;
        XPP_IF_SOME(item, next.unwrap()) {
          XPP_IF_OK(chunk, *item) {
            return Count(ok, body.take_chunk(*chunk, buf, len));
          }
          auto kind =
            item->unwrap_err().is_timeout() ? io::ErrorKind::TimedOut : io::ErrorKind::Other;
          return Count(err, io::Error(kind));
        }
        return Count(ok, 0);
      }
      // A zero-byte message is not EOF. Bound the work if a producer
      // continually supplies empty chunks.
      for (unsigned i = 0; i < 64; ++i) {
        auto next = body.poll_channel(cx, pending);
        if (!next) return none;
        XPP_IF_SOME(chunk, next.unwrap()) {
          if (!chunk->empty()) return Count(ok, body.take_chunk(*chunk, buf, len));
        }
        else {
          return body.channel_eof();
        }
      }
      cx.reschedule();
      return none;
    }

    Body        &body;
    void        *buf;
    size_t       len;
    PendingChunk pending;
    xpp::_::StreamBudget budget;
    bool                 waiting = false;
  };

  return io::_::operation<Count, Read>(*this, buf, len);
}

// HTTP writers and message decoders can embed the source when they have
// exclusive ownership. Only the public Stream needs a shared cursor.
struct _::BodyChunks final : xpp::_::StreamSource<Result<Bytes>> {
  using Item = Result<Bytes>;
  explicit BodyChunks(Body input) : body(std::move(input)) {}

  xpp::_::StreamStep<Item> poll_next(const xpp::PromiseContext &cx,
                                     xpp::_::StreamBudget      &budget) override {
    while (body.m_storage) {
      auto &source = body.m_storage.unwrap();
      if (source.is<Body::Source>() && body.m_pending.empty())
        return body.poll_source(source.get<Body::Source>(), cx, budget);
      if (!budget.allow(cx)) return none;
      if (source.is<Bytes>()) {
        budget.consumed(cx);
        return Option<Item>(Item(ok, body.into_once_bytes()));
      }
      if (!body.m_pending.empty()) {
        budget.consumed(cx);
        auto chunk     = std::move(body.m_pending);
        body.m_pending = Bytes();
        return Option<Item>(Item(ok, std::move(chunk)));
      }
      if (source.is<Body::ClosedChannel>()) {
        auto        release = std::move(body.m_guard);
        const auto *error = body.transfer_error();
        if (!error) break;
        Item failure(err, *error);
        body = Body();
        return Option<Item>(std::move(failure));
      }
      auto item = body.poll_channel(cx, pending);
      if (!item) return none;
      XPP_IF_SOME(chunk, item.unwrap()) {
        budget.consumed(cx);
        if (!chunk->empty()) return Option<Item>(Item(ok, std::move(*chunk)));
      }
    }
    return Option<Item>(none);
  }

  void detach() noexcept override {
    body.detach_source();
    pending.reset();
  }

  Body         body;
  Body::PendingChunk pending;
};

inline Stream<Result<Bytes>> Body::into_stream() && {
  return xpp::_::make_stream<Result<Bytes>, _::BodyChunks>(std::move(*this));
}

inline Promise<http::Result<Bytes>> Body::bytes() {
  if (!is_channel()) return xpp::resolve(http::Result<Bytes>(xpp::ok, into_once_bytes()));
  if (m_storage.unwrap().is<ClosedChannel>()) {
    m_storage  = none;
    m_consumer = none;
    auto release = std::move(m_guard);
    if (const auto *error = transfer_error())
      return xpp::resolve(http::Result<Bytes>(xpp::err, *error));
    return xpp::resolve(http::Result<Bytes>(xpp::ok, std::move(m_pending)));
  }

  // Share the stream's cancellation, drain notifications and poll budget.
  // Copy directly out of the owned chunks, with no intermediate read buffer.
  struct Collect final : xpp::_::PromiseNode<Result<Bytes>> {
    explicit Collect(Body &&body) : source(std::move(body)) {}

    Option<Result<Bytes>> poll(const PromiseContext &cx) override {
      while (true) {
        auto next = source.poll_next(cx, budget);
        if (!next) return none;
        auto &item = next.unwrap();
        if (!item) return Result<Bytes>(ok, Bytes::from(std::move(output)));
        auto &chunk = item.unwrap();
        if (!chunk) return Result<Bytes>(err, std::move(chunk).unwrap_err());
        if (!io::_::append_bytes(output, chunk->data(), chunk->size())) {
          const char *message = io::error_kind_message(io::ErrorKind::OutOfMemory);
          return Result<Bytes>(err, Error(Error::Kind::Body, String::from_utf8(message).unwrap()));
        }
      }
    }

    _::BodyChunks        source;
    xpp::_::StreamBudget budget;
    Vec<uint8_t>         output;
  };
  return io::_::operation<Result<Bytes>, Collect>(std::move(*this));
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_BODY_H
