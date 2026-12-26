/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_SOURCE_H
#define XPP_STREAM_SOURCE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/context.h>
#include <xpp/result.h>
#include <xpp/void.h>

namespace xpp {

template <class T> class Stream;

namespace _ {

// Charge the input, including discarded items and short reads. All
// intermediate stages on the same branch share its budget. A merge can
// still advance another branch after one exhausts its turn.
class StreamBudget {
public:
  static constexpr unsigned kOperations = 64;

  bool allow(const PromiseContext &cx) {
    if (!cx.has_budget()) return false;
    m_before = cx.remaining_budget();
    // A cursor can resume on a different worker whose local sequence
    // would otherwise collide with its preceding turn.
    static std::atomic<uint64_t> serial{1};
    if (cx.m_stream_turn == 0) cx.m_stream_turn = serial.fetch_add(1, std::memory_order_relaxed);
    if (m_turn != cx.m_stream_turn) {
      m_turn      = cx.m_stream_turn;
      m_remaining = kOperations;
    }
    if (m_remaining) return true;
    cx.reschedule();
    return false;
  }

  void consumed(const PromiseContext &cx) {
    --m_remaining;
    cx.completed(m_before);
  }

private:
  uint64_t m_turn      = 0;
  unsigned m_remaining = 0;
  unsigned m_before    = 0;
};

// None is pending. Some(None) is permanent EOF, even when T is an Option.
template <class T> using StreamStep = Option<Option<T>>;

template <class T> struct StreamSource {
  virtual ~StreamSource()                                                         = default;
  virtual StreamStep<T> poll_next(const PromiseContext &cx, StreamBudget &budget) = 0;
  // Unregister the current waiter. Keep any progress already committed
  // by the transport so a later next() can continue from the same place.
  virtual void detach() noexcept = 0;
};

template <class T> using StreamInput = Own<StreamSource<T>, PromiseNodeAllocator>;

template <class T> struct StreamCursor {
  explicit StreamCursor(StreamInput<T> input) : source(std::move(input)) {}

  StreamInput<T>                source;
  StreamBudget                  budget;
  const PromiseNode<Option<T>> *active   = nullptr;
  size_t                        requests = 0;
};

template <class T> class StreamNext final : public PromiseNode<Option<T>> {
public:
  explicit StreamNext(const Arc<StreamCursor<T>> &cursor) : m_cursor(cursor) {
    ++m_cursor->requests;
  }

  ~StreamNext() {
    if (!m_cursor) return;
    if (m_cursor->active == this) m_cursor->source->detach();
    release();
  }

  StreamStep<T> poll(const PromiseContext &cx) override {
    if (m_cursor->active && m_cursor->active != this) {
      release();
      XPP_THROW_AS(std::logic_error, "another next() is already pending");
    }
    if (!m_cursor->source) {
      release();
      return Option<T>(none);
    }

    m_cursor->active = this;
    XPP_TRY {
      auto step = m_cursor->source->poll_next(cx, m_cursor->budget);
      if (cx.failed()) {
        close();
        return none;
      }
      if (step) {
        if (!step.unwrap()) m_cursor->source.reset();
        release();
      }
      return step;
    }
    XPP_CATCH(...) {
      if (m_cursor) close();
      XPP_RETHROW();
    }
  }

private:
  // A failing source may have partially consumed an item. End the stream
  // before a checked continuation can call next() again.
  void close() noexcept {
    m_cursor->source.reset();
    release();
  }

  // all() and then() can retain a completed node. Let the next caller
  // acquire the cursor as soon as the value is delivered.
  void release() noexcept {
    auto cursor = std::move(m_cursor);
    if (cursor->active == this) cursor->active = nullptr;
    --cursor->requests;
  }

  Arc<StreamCursor<T>> m_cursor;
};

template <class R> struct StreamResult;

template <class T, class E> struct StreamResult<Result<T, E>> {
  using Item   = Result<T, E>;
  using Value  = typename FixVoid<T>::Type;
  using Output = Result<Option<Value>, E>;

  Output operator()(Option<Item> item) const {
    if (!item) return Output(ok, none);
    auto &result = item.unwrap();
    if (result.is_err()) return Output(err, std::move(result).unwrap_err());
    return Output(ok, success(std::move(result), std::is_void<T>()));
  }

private:
  static Option<Value> success(Item &&result, std::false_type) {
    return std::move(result).ok();
  }

  static Option<Value> success(Item &&, std::true_type) {
    return Void{};
  }
};

struct StreamAccess {
  template <class T> static void check(const Stream<T> &stream) {
    if (!stream.m_cursor) XPP_THROW_AS(std::logic_error, "stream was moved");
    if (stream.m_cursor->requests)
      XPP_THROW_AS(std::logic_error,
                   "finish outstanding next() requests before consuming a stream");
  }

  template <class T> static StreamInput<T> take(Stream<T> &stream) {
    check(stream);
    auto cursor = std::move(stream.m_cursor);
    return std::move(cursor->source);
  }
};

template <class T, class Source, class... Args> Stream<T> make_stream(Args &&...args) {
  return Stream<T>(StreamInput<T>(promise::allocate<Source>(nullptr, std::forward<Args>(args)...)));
}

} // namespace _
} // namespace xpp

#endif // XPP_STREAM_SOURCE_H
