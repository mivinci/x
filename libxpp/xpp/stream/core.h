/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_CORE_H
#define XPP_STREAM_CORE_H

#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/panic.h>
#include <xpp/stream/consume.h>
#include <xpp/stream/source.h>
#include <xpp/stream/transform.h>

namespace xpp {

/**
 * @brief A move-only cursor over a sequence of asynchronous values.
 *
 * Use next() to pull a single item or move the stream into a combinator.
 * Drive the cursor and its requests serially on the consumer thread.
 * For loop-bound sources use the owner loop. A promise returned by next()
 * keeps the cursor alive across moves and destruction of the stream.
 */
template <class T> class Stream {
  static_assert(!std::is_void<T>::value && !std::is_reference<T>::value,
                "Stream requires owned values. Use xpp::Void for an event without a payload.");

public:
  using ValueType = T;

  Stream(Stream &&) noexcept            = default;
  Stream &operator=(Stream &&) noexcept = default;
  Stream(const Stream &)                = delete;
  Stream &operator=(const Stream &)     = delete;

  /// Pull on first poll. Only one request may be pending at a time.
  /// Dropping it cancels the wait. None denotes permanent end of stream.
  Promise<Option<T>> next() {
    if (!m_cursor) XPP_THROW_AS(std::logic_error, "next() on a moved stream");
    auto *node = _::promise::allocate<_::StreamNext<T>>(nullptr, m_cursor);
    return Promise<Option<T>>(_::OwnPromiseNode<Option<T>>(node));
  }

  /// For Result<U, E> items, expose Ok(Some(value)), Ok(None) or Err(e).
  /// A successful void item is represented by xpp::Void.
  template <class R = T> Promise<typename _::StreamResult<R>::Output> next_result() {
    return next().then(_::StreamResult<R>{});
  }

  /// Transform each item synchronously, transferring it to the callback.
  template <class F> auto map(F &&fn) && -> Stream<_::StoredResult<F, T>> {
    using U = _::StoredResult<F, T>;
    static_assert(std::is_same<_::SyncValue<U>, U>::value,
                  "Stream::map requires a synchronous owned result");
    using Source = _::StreamMap<T, U, typename std::decay<F>::type>;
    return _::make_stream<U, Source>(_::StreamAccess::take(*this), std::forward<F>(fn));
  }

  /// Inspect each item by const reference and forward matching values.
  template <class F> Stream filter(F &&predicate) && {
    static_assert(std::is_convertible<_::StoredResult<F, const T &>, bool>::value,
                  "Stream::filter requires a synchronous predicate");
    using Source = _::StreamFilter<T, typename std::decay<F>::type>;
    return _::make_stream<T, Source>(_::StreamAccess::take(*this), std::forward<F>(predicate));
  }

  /// Release the input as soon as count items have been delivered.
  Stream take(size_t count) && {
    return _::make_stream<T, _::StreamTake<T>>(_::StreamAccess::take(*this), count);
  }

  /// Reduce items in order, returning the seed for an empty stream.
  template <class A, class F> Promise<A> fold(A seed, F &&fn) && {
    static_assert(std::is_same<A, _::StoredResult<F, A, T>>::value,
                  "Stream::fold must return an accumulator of the seed type");
    using Node = _::StreamFold<T, A, typename std::decay<F>::type>;
    auto *node = _::promise::allocate<Node>(nullptr, _::StreamAccess::take(*this), std::move(seed),
                                            std::forward<F>(fn));
    return Promise<A>(_::OwnPromiseNode<A>(node));
  }

  /// Finish processing each item before pulling the next.
  template <class F> auto for_each(F &&fn) && -> _::StoredResult<F, T> {
    return std::move(*this).for_each_concurrent(1, std::forward<F>(fn));
  }

  /**
   * @brief Drive up to limit visitors on this task. Only pull with a free slot.
   *
   * A visitor returns Promise<void> or Promise<Result<void, E>>. The first
   * observed Err drops the input and outstanding children. A visitor taking
   * const T& may borrow the item for the lifetime of its returned promise.
   */
  template <class F> auto for_each_concurrent(size_t limit, F &&fn) && -> _::StoredResult<F, T> {
    if (!limit) XPP_THROW_AS(std::invalid_argument, "stream concurrency limit must be positive");
    using Node   = _::StreamForEach<T, typename std::decay<F>::type>;
    using Output = typename Node::Output;
    auto *node =
      _::promise::allocate<Node>(nullptr, _::StreamAccess::take(*this), limit, std::forward<F>(fn));
    return Promise<Output>(_::OwnPromiseNode<Output>(node));
  }

private:
  friend struct _::StreamAccess;
  template <class U, class Source, class... Args> friend Stream<U> _::make_stream(Args &&...args);

  explicit Stream(_::StreamInput<T> source)
      : m_cursor(Arc<_::StreamCursor<T>>::make(std::move(source))) {}

  Arc<_::StreamCursor<T>> m_cursor;
};

} // namespace xpp

#endif // XPP_STREAM_CORE_H
