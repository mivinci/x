/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/combinators.h - Combine promises and drive asynchronous loops.
 *
 * all(Promise<Ts>...) waits for all input promises and collects results
 * into a std::tuple. All-void inputs return Promise<void>.
 *
 * race(Promise<T>, Promise<T>...) resolves with the first ready promise,
 * discarding all others. Homogeneous types only. "First" is decided at
 * poll time: when several inputs became ready since the last poll (e.g.
 * resolved back-to-back before the waiter was resumed), the earliest in
 * argument order wins — not the one resolved earliest in wall time.
 *
 * C++11-compatible. Header-only.
 */
#ifndef XPP_PROMISE_COMBINATORS_H
#define XPP_PROMISE_COMBINATORS_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <new>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/core.h>
#include <xpp/promise/error.h>
#include <xpp/promise/node.h>
#include <xpp/promise/operation.h>
#include <xpp/promise/relay.h>
#include <xpp/result.h>
#include <xpp/scheduler.h>
#include <xpp/vec.h>
#include <xpp/void.h>

#include <x/base/event.h>
#include <x/base/list.h>

#if XPP_HAS_COROUTINES
#include <xpp/promise/coroutine.h>
#endif

namespace xpp {

/* ── Internal: extract node from a moved Promise ──────────────────── */

namespace _ {

template <class Expected, class... Rest> struct AllSame : std::false_type {};
template <class Expected> struct AllSame<Expected> : std::true_type {};
template <class Expected, class... Rest>
struct AllSame<Expected, Expected, Rest...> : AllSame<Expected, Rest...> {};

template <size_t... Indices> struct IndexSequence {};
template <size_t Count, size_t... Indices>
struct MakeIndexSequence : MakeIndexSequence<Count - 1, Count - 1, Indices...> {};
template <size_t... Indices> struct MakeIndexSequence<0, Indices...> {
  using Type = IndexSequence<Indices...>;
};

// Split a large set of sleeping children without charging work credits
// for empty polls. A real wake can coalesce with the request to run the
// next slice. Remember it separately so a ready prefix is revisited,
// while an entirely idle set stops after one sweep.
struct ScanCursor {
  size_t    next = 0;
  WaitRelay relay;
  bool      drivable = false;
};

class BranchScan {
public:
  BranchScan(ScanCursor &cursor, const PromiseContext &cx, size_t width)
      : start(cursor.next), m_cursor(cursor), m_cx(cx), m_large(width > kSlice),
        m_route(cx, cursor.relay, m_large) {
    cursor.next = 0;
    if (!start) cursor.drivable = false;
    if (m_large && cursor.relay.wake) {
      if (!start) cursor.relay.destination().notified.store(false, std::memory_order_relaxed);
      (void)cx.waker();
    }
  }

  bool allow(size_t i) {
    if (m_cx.failed()) return false;
    if (m_scanned < kSlice && m_cx.remaining_budget()) {
      ++m_scanned;
      return true;
    }
    m_cursor.next = i;
    m_route.detach();
    m_cx.reschedule();
    return false;
  }

  // For a small set, only actual work exhaustion can have split a scan.
  // A single fresh pass avoids allocating a second waker on this path.
  bool pending(bool drivable = false) {
    remember(drivable);
    auto &relay = m_cursor.relay;
    if (start && (!m_large ||
                  (relay.wake && relay.destination().notified.load(std::memory_order_acquire)))) {
      m_route.detach();
      m_cx.reschedule();
      return true;
    }
    return m_cursor.drivable;
  }

  void remember(bool drivable) {
    m_cursor.drivable = m_cursor.drivable || drivable;
  }

  const size_t start;

private:
  static constexpr unsigned kSlice = 128;
  ScanCursor               &m_cursor;
  const PromiseContext     &m_cx;
  bool                      m_large;
  WaitRelay::Scope          m_route;
  unsigned                  m_scanned = 0;
};

/* ── AllTuplePromiseNode<Ts...> ───────────────────────────────────── */
/*
 * Heterogeneous all. Stores one PromiseNode per input type. Polls all
 * not-done children with the same waker. When all are done, collects
 * results into a tuple.
 */
template <class... Ts>
class AllTuplePromiseNode : public PromiseNode<std::tuple<typename FixVoid<Ts>::Type...>> {
public:
  using ResultType          = std::tuple<typename FixVoid<Ts>::Type...>;
  static constexpr size_t N = sizeof...(Ts);

  explicit AllTuplePromiseNode(Promise<Ts> &&...promises)
      : m_children{_extract_node(std::move(promises))...} {}

  Option<ResultType> poll(const PromiseContext &cx) override {
    return poll_all(cx, typename MakeIndexSequence<N>::Type{});
  }

private:
  std::tuple<_::OwnPromiseNode<Ts>...>              m_children;
  std::tuple<Option<typename FixVoid<Ts>::Type>...> m_results;
  size_t                                            m_remaining = N;
  ScanCursor                                        m_cursor;

  template <size_t... Is>
  Option<ResultType> poll_all(const PromiseContext &cx, IndexSequence<Is...>) {
    // List initialization sequences the polls in argument order in C++11.
    BranchScan scan(m_cursor, cx, N);
    bool       more = true;
    static_cast<void>(std::initializer_list<int>{(more = more && poll_one<Is>(cx, scan), 0)...});
    if (m_remaining != 0) {
      if (more) scan.pending();
      return none;
    }
    // Option<T&>::unwrap() preserves the reference even on an rvalue Option.
    return Option<ResultType>(ResultType(std::move(std::get<Is>(m_results)).unwrap()...));
  }

  template <size_t I> bool poll_one(const PromiseContext &w, BranchScan &scan) {
    if (I >= scan.start && !std::get<I>(m_results).is_some()) {
      if (!scan.allow(I)) return false;
      unsigned before = w.remaining_budget();
      auto r = std::get<I>(m_children)->poll(w);
      if (r.is_some()) {
        w.completed(before);
        std::get<I>(m_results) = std::move(r);
        m_remaining--;
      }
    }
    return true;
  }
};

/* ── AllVoidPromiseNode<N> ────────────────────────────────────────── */
/*
 * All-void special case. No results to collect — just count remaining.
 */
template <size_t N> class AllVoidPromiseNode : public PromiseNode<void> {
public:
  template <class... Promises>
  explicit AllVoidPromiseNode(Promises &&...promises)
      : m_children{_extract_node(std::forward<Promise<void>>(promises))...}, m_done{},
        m_remaining(N) {
    static_assert(sizeof...(Promises) == N, "promise count mismatch");
  }

  Option<Void> poll(const PromiseContext &cx) override {
    BranchScan scan(m_cursor, cx, N);
    for (size_t i = scan.start; i < N; i++) {
      if (!m_done[i]) {
        if (!scan.allow(i)) return none;
        unsigned before = cx.remaining_budget();
        if (m_children[i]->poll(cx).is_some()) {
          cx.completed(before);
          m_done[i] = true;
          m_remaining--;
        }
      }
    }
    if (m_remaining == 0) return Option<Void>(Void{});
    scan.pending();
    return none;
  }

private:
  OwnPromiseNode<void> m_children[N];
  bool                 m_done[N];
  size_t               m_remaining;
  ScanCursor           m_cursor;
};

// A blocking waiter can drive a race if any pending branch can make
// progress. Isolate each branch's loop check from its siblings and
// preserve any constraint already recorded by an enclosing all().
class RacePoll {
public:
  explicit RacePoll(const PromiseContext &cx) : m_cx(cx), m_outer(cx.m_undriven) {}

  ~RacePoll() {
    m_cx.m_undriven = m_outer;
  }

  template <class T> Option<typename PromiseNode<T>::ValueType> poll(OwnPromiseNode<T> &child) {
    return poll_branch([&](const PromiseContext &cx) { return child->poll(cx); });
  }

  // A reusable stream source participates in the same loop checks as a
  // one-shot promise, including a pending pull alongside active children.
  template <class F>
  auto poll_branch(F &&poll_one) -> decltype(poll_one(std::declval<const PromiseContext &>())) {
    if (m_cx.failed()) return none;
    m_cx.m_undriven = false;
    auto result     = poll_one(m_cx);
    // A completed input cannot wake a traversal that still has work.
    if (!result) m_all_undriven = m_all_undriven && m_cx.m_undriven;
    return result;
  }

  None pending() {
    m_outer = m_outer || m_all_undriven;
    return none;
  }

  None pending(BranchScan &scan) {
    m_outer = m_outer || !scan.pending(!m_all_undriven);
    return none;
  }

  None paused(BranchScan &scan) {
    scan.remember(!m_all_undriven);
    return none;
  }

private:
  const PromiseContext &m_cx;
  bool                  m_outer;
  bool                  m_all_undriven = true;
};

/* ── RacePromiseNode<T, N> ────────────────────────────────────────── */
/*
 * Polls all children with the same waker. A continuation can retain its
 * dependency until a later promise resolves. Drop losing branches here
 * so their timers and waiter registrations end before that continuation.
 */
template <class T, size_t N> class RacePromiseNode : public PromiseNode<T> {
public:
  using ValueType = typename PromiseNode<T>::ValueType;

  template <class... Promises>
  explicit RacePromiseNode(Promises &&...promises)
      : m_children{_extract_node(std::forward<Promise<T>>(promises))...} {
    static_assert(sizeof...(Promises) == N, "promise count mismatch");
  }

  Option<ValueType> poll(const PromiseContext &cx) override {
    return poll_ordered(cx, [](size_t) {});
  }

protected:
  // select() chooses the next input lazily. Keep the same budget, loop
  // checks and release-before-continuation ordering for both operations.
  template <class Order> Option<ValueType> poll_ordered(const PromiseContext &cx, Order order) {
    RacePoll race(cx);
    BranchScan scan(m_cursor, cx, N);
    for (size_t i = scan.start; i < N; i++) {
      if (!scan.allow(i)) return race.paused(scan);
      order(i);
      unsigned before = cx.remaining_budget();
      auto r = race.poll(m_children[i]);
      if (r.is_some()) {
        cx.completed(before);
        for (size_t j = 0; j < N; ++j) {
          if (j != i) m_children[j].reset();
        }
        return r;
      }
    }
    return race.pending(scan);
  }

  OwnPromiseNode<T> m_children[N];

private:
  ScanCursor m_cursor;
};

template <class T>
class TimeoutPromiseNode final : public PromiseNode<Option<typename FixVoid<T>::Type>> {
public:
  using Value = typename FixVoid<T>::Type;

  TimeoutPromiseNode(uint64_t ms, Promise<T> &&operation)
      : m_ms(ms), m_operation(_extract_node(std::move(operation), "timeout() on empty promise")) {}

  Option<Option<Value>> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    RacePoll race(cx);
    auto     result = race.poll(m_operation);
    if (cx.failed()) return none;
    if (result) {
      m_timer.reset();
      return Option<Option<Value>>(std::move(result));
    }
    // Zero is a single non-blocking poll. A ready operation never needs
    // a timer, even if it was created outside a WaitScope.
    if (m_ms) {
      if (!m_timer) m_timer = _extract_node(xpp::after(m_ms));
      if (!race.poll(m_timer)) return race.pending();
    }
    m_operation.reset();
    return Option<Value>(none);
  }

private:
  uint64_t             m_ms;
  OwnPromiseNode<T>    m_operation;
  OwnPromiseNode<void> m_timer;
};

template <class Func> class RepeatWhileNode final : public PromiseNode<void> {
public:
  template <class F> explicit RepeatWhileNode(F &&fn) : m_fn(std::forward<F>(fn)) {}

  Option<Void> poll(const PromiseContext &cx) override {
    // Bound each turn even when the peer has pipelined many ready frames.
    for (unsigned i = 0; i < 64; ++i) {
      if (!cx.has_budget()) return none;
      unsigned before = cx.remaining_budget();
      if (!m_child) m_child = _extract_node(m_fn(), "repeat_while() received an empty promise");
      auto more = m_child->poll(cx);
      if (!more) return none;
      cx.completed(before);
      m_child.reset();
      if (!more.unwrap()) return Void{};
    }
    cx.reschedule();
    return none;
  }

private:
  // A child may borrow the callable, including across coroutine suspensions.
  Func                 m_fn;
  OwnPromiseNode<bool> m_child;
};

// Require an explicit decision about each value. A void step always
// continues, while an error ends the traversal and cancels its siblings.
template <class Step> struct ConcurrentStep;

template <> struct ConcurrentStep<Promise<void>> {
  using Type = void;
  static bool failed(Void) {
    return false;
  }
  static Void done() {
    return {};
  }
};

template <class E> struct ConcurrentStep<Promise<Result<void, E>>> {
  using Type = Result<void, E>;
  static bool failed(const Type &result) {
    return result.is_err();
  }
  static Type done() {
    return ok;
  }
};

// A worker publishes its result before its captures are released on the
// loop. Put the next refill behind queued completions, even when other
// ready tasks keep waking the batch. Plain posts are discarded at shutdown,
// so the loop owns the entry until dispatch or cancellation.
struct BatchRefill final : LoopTask {
  explicit BatchRefill(PromiseResolver<void> &&ready) : ready(std::move(ready)) {
    cancel = [](LoopTask *task) {
      Own<BatchRefill> entry(static_cast<BatchRefill *>(task));
      xListDel(entry.get());
      if (entry->ready.is_pending()) entry->ready.reject(AsyncError::Cancelled);
    };
  }

  static void resume(void *arg) {
    Own<BatchRefill> entry(static_cast<BatchRefill *>(arg));
    xListDel(entry.get());
    entry->ready.resolve();
  }

  static OwnPromiseNode<void> post(xEventLoop loop) {
    const auto      &owner = LoopState::get(loop);
    auto             next  = manual_promise<void>(&owner);
    Own<BatchRefill> entry(new (std::nothrow) BatchRefill(std::move(next.second)));
    if (!entry) {
      next.second.reject(AsyncError::OutOfMemory);
    } else if (xEventLoopPost(loop, resume, entry.get()) != xErrno_Ok) {
      entry->ready.reject(submission_failure("could not schedule for_each_concurrent() refill"));
    } else {
      owner->track(entry.release());
    }
    return _extract_node(std::move(next.first));
  }

  PromiseResolver<void> ready;
};

template <class Iterator, class Func,
          class Step = ConcurrentStep<StoredResult<Func, decltype(*std::declval<Iterator &>())>>>
class ForEachConcurrentNode final : public PromiseNode<typename Step::Type> {
public:
  using T     = typename Step::Type;
  using Value = typename FixVoid<T>::Type;

  template <class F>
  ForEachConcurrentNode(Iterator first, Iterator last, size_t limit, F &&fn)
      : m_next(std::move(first)), m_end(std::move(last)), m_limit(limit),
        m_fn(std::forward<F>(fn)) {}

  Option<Value> poll(const PromiseContext &cx) override {
    // Any pending child can free a slot or fail the batch. A discarded
    // sibling's loop must not constrain the continuation after an error.
    RacePoll progress(cx);
    // Amortize dispatch for immediately ready inputs. With pending children,
    // revisit them sooner, but grow a large window geometrically to avoid
    // rescanning its entire pending prefix for every few new items.
    const size_t budget = m_active.empty() ? 32 : std::max<size_t>(4, m_active.len() / 2);
    BranchScan   scan(m_cursor, cx, m_limit);
    size_t       i = scan.start;
    while (i < m_active.len() || (i < m_limit && m_next != m_end)) {
      if (!scan.allow(i)) return progress.paused(scan);
      unsigned before = cx.remaining_budget();
      if (i == m_active.len()) {
        // Count admissions across polls, including unrelated wakes.
        if (m_started >= budget) {
          m_started = 0;
          auto loop = xEventLoopCurrent();
          if (!loop) {
            cx.reschedule();
            return none;
          }
          m_refill = BatchRefill::post(loop);
        }
        if (m_refill) {
          if (!progress.poll(m_refill)) return progress.pending(scan);
          m_refill.reset();
        }
        m_active.push(
          _extract_node(m_fn(*m_next), "for_each_concurrent() received an empty promise"));
        ++m_next;
        ++m_started;
      }
      auto result = progress.poll(m_active[i]);
      if (!result) {
        ++i;
        continue;
      }
      cx.completed(before);
      m_active.swap_remove(i);
      if (Step::failed(result.unwrap())) {
        m_refill.reset();
        m_active.clear();
        return result;
      }
    }

    if (m_active.len()) return progress.pending(scan);
    return Step::done();
  }

private:
  Iterator             m_next;
  Iterator             m_end;
  size_t               m_limit;
  size_t               m_started = 0;
  ScanCursor           m_cursor;
  Func                 m_fn;
  OwnPromiseNode<void> m_refill;
  // A child may borrow the callable. Destroy all children before it.
  Vec<OwnPromiseNode<T>> m_active;
};

} // namespace _

/* ── Public API: all ──────────────────────────────────────────────── */

/**
 * @brief Wait for all promises to resolve, collecting results into a tuple.
 *
 * Heterogeneous: each promise may have a different type.
 * - all(Promise<int>, Promise<string>) → Promise<tuple<int, string>>
 * - all(Promise<void>, Promise<int>)   → Promise<tuple<Void, int>>
 *
 * When ALL inputs are Promise<void>, returns Promise<void> instead of
 * Promise<tuple<Void, Void, ...>>.
 *
 * @code
 *   auto [a, b] = xpp::all(fetch_int(), fetch_str()).await();
 *   xpp::all(prefetch(0), prefetch(1)).await();  // all-void → void
 * @endcode
 */
template <class... Ts>
auto all(Promise<Ts>... promises) ->
  typename std::enable_if<_::AllSame<void, Ts...>::value, Promise<void>>::type {
  static_assert(sizeof...(Ts) > 0, "all() requires at least one promise");
  constexpr size_t N = sizeof...(Ts);
  auto *node = _::promise::allocate<_::AllVoidPromiseNode<N>>(nullptr, std::move(promises)...);
  return Promise<void>(_::OwnPromiseNode<void>(node));
}

template <class... Ts>
auto all(Promise<Ts>... promises) ->
  typename std::enable_if<!_::AllSame<void, Ts...>::value,
                          Promise<std::tuple<typename FixVoid<Ts>::Type...>>>::type {
  static_assert(sizeof...(Ts) > 0, "all() requires at least one promise");
  auto *node = _::promise::allocate<_::AllTuplePromiseNode<Ts...>>(nullptr, std::move(promises)...);
  return Promise<std::tuple<typename FixVoid<Ts>::Type...>>(
    _::OwnPromiseNode<std::tuple<typename FixVoid<Ts>::Type...>>(node));
}

/* ── Public API: race ─────────────────────────────────────────────── */

/**
 * @brief Resolve with the first ready promise, discarding the rest.
 *
 * Homogeneous: all promises must have the same type T.
 * When one promise resolves, the others are destroyed (their destructors
 * run — e.g., TimerPromiseNode stops its timer).
 *
 * @code
 *   auto r = xpp::race(fetch(url), fetch(mirror)).await();
 * @endcode
 */
template <class T, class... Rest> Promise<T> race(Promise<T> first, Promise<Rest>... rest) {
  static_assert(_::AllSame<T, Rest...>::value,
                "race() requires all promises to have the same type");
  constexpr size_t N = 1 + sizeof...(Rest);
  auto            *node =
    _::promise::allocate<_::RacePromiseNode<T, N>>(nullptr, std::move(first), std::move(rest)...);
  return Promise<T>(_::OwnPromiseNode<T>(node));
}

/// Poll the operation first, starting a timer on the first pending poll.
/// A ready operation wins ties. Expiry drops the operation and returns
/// None. Exceptions propagate. A successful void operation gives Some(Void).
template <class T>
Promise<Option<typename FixVoid<T>::Type>> timeout(uint64_t ms, Promise<T> operation) {
  using Result = Option<typename FixVoid<T>::Type>;
  auto *node   = _::promise::allocate<_::TimeoutPromiseNode<T>>(nullptr, ms, std::move(operation));
  return Promise<Result>(_::OwnPromiseNode<Result>(node));
}

/// Run one asynchronous step at a time until it returns false. The stored
/// callable returns Promise<bool> and can own the state of the whole loop.
template <class Func> Promise<void> repeat_while(Func &&fn) {
  using Node = _::RepeatWhileNode<typename std::decay<Func>::type>;
  auto *node = _::promise::allocate<Node>(nullptr, std::forward<Func>(fn));
  return Promise<void>(_::OwnPromiseNode<void>(node));
}

/// Lazily run up to limit child promises on the calling task. A step
/// returns Promise<void> or Promise<Result<void, E>>. The first observed
/// Err drops the other children before returning it. Keep the input and
/// any borrowed elements valid through completion or cancellation.
template <class Iterator, class Func>
auto for_each_concurrent(Iterator first, Iterator last, size_t limit,
                         Func &&fn) -> _::StoredResult<Func, decltype(*first)> {
  if (!limit)
    XPP_THROW_AS(std::invalid_argument, "for_each_concurrent() requires a positive limit");
  using Node = _::ForEachConcurrentNode<Iterator, typename std::decay<Func>::type>;
  using T    = typename Node::T;
  auto *node = _::promise::allocate<Node>(nullptr, std::move(first), std::move(last), limit,
                                          std::forward<Func>(fn));
  return Promise<T>(_::OwnPromiseNode<T>(node));
}

/// Borrow a named range. A temporary container would expire before the first poll.
template <class Range, class Func>
auto for_each_concurrent(Range &range, size_t limit,
                         Func &&fn) -> decltype(xpp::for_each_concurrent(std::begin(range),
                                                                         std::end(range), limit,
                                                                         std::forward<Func>(fn))) {
  return xpp::for_each_concurrent(std::begin(range), std::end(range), limit,
                                  std::forward<Func>(fn));
}

} // namespace xpp

#endif // XPP_PROMISE_COMBINATORS_H
