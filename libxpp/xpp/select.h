/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * select.h - Wait for one input, then run its handler.
 */

#ifndef XPP_SELECT_H
#define XPP_SELECT_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/pair.h>
#include <xpp/promise/combinators.h>

#include <x/base/time.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace _ {

template <class T> struct PriorityInput {
  Promise<T> input;
};

// The wrapper prevents then() from polling a handler before the race
// has dropped every other input. Keep the winning input and its captured
// value alive across suspensions of a coroutine handler.
template <class P> struct Selected {
  P handler;
};

template <class T, class F> struct SelectHandler {
  using Output = StoredResult<F, T>;
  using Next   = Promise<typename ReducePromise<Output>::Type>;
  struct Invoke {
    F      handler;
    T      value;
    Output operator()() {
      return handler(std::forward<T>(value));
    }
  };
  F handler;

  Selected<Next> operator()(T value) {
    return {xpp::lazy(Invoke{std::move(handler), std::forward<T>(value)})};
  }
};

template <class F> struct SelectHandler<void, F> {
  using Next = Promise<typename ReducePromise<StoredResult<F>>::Type>;
  F handler;

  Selected<Next> operator()() {
    return {xpp::lazy(std::move(handler))};
  }
};

template <class P> struct SelectInput {
  Promise<Selected<P>> wait;
  bool                 priority;
};

template <class T, class F>
SelectInput<typename SelectHandler<T, F>::Next> select_input(Pair<Promise<T>, F> item) {
  return {item.first.then(SelectHandler<T, F>{std::move(item.second)}), false};
}

template <class T, class F>
SelectInput<typename SelectHandler<T, F>::Next> select_input(Pair<PriorityInput<T>, F> item) {
  return {item.first.input.then(SelectHandler<T, F>{std::move(item.second)}), true};
}

inline uint64_t &select_seed() {
  static std::atomic<uint64_t> sequence{0};
  static thread_local uint64_t seed = xMonoNs() + sequence.fetch_add(1, std::memory_order_relaxed);
  return seed;
}

// SplitMix64 for branch ordering. Discard the short initial range so that
// every index has exactly the same number of possible draws.
inline size_t select_index(uint64_t &seed, size_t count) {
  const uint64_t threshold = (uint64_t{0} - count) % count;
  uint64_t       draw;
  do {
    seed += UINT64_C(0x9e3779b97f4a7c15);
    draw = seed;
    draw = (draw ^ (draw >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    draw = (draw ^ (draw >> 27)) * UINT64_C(0x94d049bb133111eb);
    draw ^= draw >> 31;
  } while (draw < threshold);
  return static_cast<size_t>(draw % count);
}

template <class P, size_t N> class SelectNode final : public RacePromiseNode<Selected<P>, N> {
  using Base = RacePromiseNode<Selected<P>, N>;

public:
  template <class... Inputs>
  explicit SelectNode(Inputs &&...inputs) : Base(std::move(inputs.wait)...) {
    // A stable priority prefix in declaration order. The suffix has no
    // order yet, so displaced ordinary inputs can occupy any free slot.
    const bool priority[N] = {inputs.priority...};
    for (size_t i = 0; i < N; ++i) {
      if (!priority[i]) continue;
      if (i != m_ordered) std::swap(this->m_children[i], this->m_children[m_ordered]);
      ++m_ordered;
    }
  }

  Option<Selected<P>> poll(const PromiseContext &cx) override {
    return this->poll_ordered(cx, [this](size_t i) {
      // Incremental Fisher-Yates. A budget yield resumes the same pass.
      // Once all inputs have slept, later wakes reuse the permutation.
      if (i < m_ordered || i + 1 == N) return;
      size_t pick;
#if X_SIMULATION
      if (auto sim = xSimCurrent())
        pick = i + xSimChoose(sim, xSimDomain_Select, i, N - i);
      else
#endif
        pick = i + select_index(select_seed(), N - i);
      if (pick != i) std::swap(this->m_children[i], this->m_children[pick]);
      ++m_ordered;
    });
  }

private:
  size_t m_ordered = 0;
};

template <class P, class... Rest> P select_inputs(SelectInput<P> first, Rest... rest) {
  static_assert(AllSame<SelectInput<P>, Rest...>::value,
                "select() handlers must produce the same result type");
  using Node  = SelectNode<P, 1 + sizeof...(Rest)>;
  using Value = Selected<P>;
  Promise<Value> choice(
    OwnPromiseNode<Value>(promise::allocate<Node>(nullptr, std::move(first), std::move(rest)...)));
  return choice.then([](Value selected) { return std::move(selected.handler); });
}

} // namespace _

/// Check this input before ordinary inputs, in declaration order.
template <class T> _::PriorityInput<T> priority(Promise<T> input) {
  return {std::move(input)};
}

/// Accept pairs of (input, handler). Each handler produces R or Promise<R>.
/// Ordinary inputs are polled in a fresh random order for each selection.
template <class First, class... Rest>
auto select(First first,
            Rest... rest) -> decltype(_::select_inputs(_::select_input(std::move(first)),
                                                       _::select_input(std::move(rest))...)) {
  return _::select_inputs(_::select_input(std::move(first)), _::select_input(std::move(rest))...);
}

} // namespace xpp

// Map parenthesized pairs to make_pair calls. Only inspect whether the
// next argument starts with a parenthesis, so commas in lambda captures,
// template arguments and function bodies pass through untouched. Defer
// each recursive step one scan to allow C++11 preprocessors to expand it.
#define XPP_SELECT_DETAIL_EMPTY()
#define XPP_SELECT_DETAIL_AGAIN() XPP_SELECT_DETAIL_PAIR
#define XPP_SELECT_DETAIL_MORE(...) \
  , XPP_SELECT_DETAIL_AGAIN XPP_SELECT_DETAIL_EMPTY()()(__VA_ARGS__)
#define XPP_SELECT_DETAIL_END(...)
#define XPP_SELECT_DETAIL_PAREN(...)             unused, XPP_SELECT_DETAIL_MORE
#define XPP_SELECT_DETAIL_NEXT_(ignore, fn, ...) fn
#define XPP_SELECT_DETAIL_NEXT(...) \
  XPP_SELECT_DETAIL_NEXT_(__VA_ARGS__, XPP_SELECT_DETAIL_END, unused)
#define XPP_SELECT_DETAIL_PAIR(pair, next, ...) \
  ::xpp::make_pair pair XPP_SELECT_DETAIL_NEXT(XPP_SELECT_DETAIL_PAREN next)(next, __VA_ARGS__)
#define XPP_SELECT_DETAIL_EXPAND1(...) __VA_ARGS__
#define XPP_SELECT_DETAIL_EXPAND3(...) \
  XPP_SELECT_DETAIL_EXPAND1(XPP_SELECT_DETAIL_EXPAND1(XPP_SELECT_DETAIL_EXPAND1(__VA_ARGS__)))
#define XPP_SELECT_DETAIL_EXPAND9(...) \
  XPP_SELECT_DETAIL_EXPAND3(XPP_SELECT_DETAIL_EXPAND3(XPP_SELECT_DETAIL_EXPAND3(__VA_ARGS__)))
#define XPP_SELECT_DETAIL_EXPAND27(...) \
  XPP_SELECT_DETAIL_EXPAND9(XPP_SELECT_DETAIL_EXPAND9(XPP_SELECT_DETAIL_EXPAND9(__VA_ARGS__)))
#define XPP_SELECT_DETAIL_EXPAND81(...) \
  XPP_SELECT_DETAIL_EXPAND27(XPP_SELECT_DETAIL_EXPAND27(XPP_SELECT_DETAIL_EXPAND27(__VA_ARGS__)))

/// XPP_SELECT((stop.cancelled(), [] {}), (rx.recv(), handle_message))
#define XPP_SELECT(...) \
  ::xpp::select(XPP_SELECT_DETAIL_EXPAND81(XPP_SELECT_DETAIL_PAIR(__VA_ARGS__, end, unused)))

#endif // XPP_SELECT_H
