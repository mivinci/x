/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_TRANSFORM_H
#define XPP_STREAM_TRANSFORM_H

#include <cstddef>
#include <utility>

#include <xpp/stream/source.h>

namespace xpp {
namespace _ {

template <class T> struct StreamTake final : StreamSource<T> {
  StreamTake(StreamInput<T> source, size_t count) : input(std::move(source)), remaining(count) {
    if (remaining == 0) input.reset();
  }

  StreamStep<T> poll_next(const PromiseContext &cx, StreamBudget &budget) override {
    if (!input) return Option<T>(none);
    auto item = input->poll_next(cx, budget);
    if (item && item.unwrap() && --remaining == 0) input.reset();
    return item;
  }

  void detach() noexcept override {
    if (input) input->detach();
  }

  StreamInput<T> input;
  size_t         remaining;
};

template <class T, class Predicate> struct StreamFilter final : StreamSource<T> {
  template <class F>
  StreamFilter(StreamInput<T> source, F &&fn)
      : input(std::move(source)), predicate(std::forward<F>(fn)) {}

  StreamStep<T> poll_next(const PromiseContext &cx, StreamBudget &budget) override {
    if (!input) return Option<T>(none);
    for (;;) {
      auto item = input->poll_next(cx, budget);
      if (!item || !item.unwrap()) return item;
      // Option<Arc<T>> and Option<Box<T>> expose the owning value on
      // rvalue unwrap. Keep it alive for the predicate and forward it.
      T &&value = std::move(item).unwrap().unwrap();
      if (predicate(static_cast<const T &>(value))) return Option<T>(std::move(value));
    }
  }

  void detach() noexcept override {
    if (input) input->detach();
  }

  StreamInput<T> input;
  Predicate      predicate;
};

template <class T, class U, class Func> struct StreamMap final : StreamSource<U> {
  template <class F>
  StreamMap(StreamInput<T> source, F &&fn) : input(std::move(source)), map(std::forward<F>(fn)) {}

  StreamStep<U> poll_next(const PromiseContext &cx, StreamBudget &budget) override {
    if (!input) return Option<U>(none);
    auto item = input->poll_next(cx, budget);
    if (!item) return none;
    if (!item.unwrap()) return Option<U>(none);
    return Option<U>(map(std::move(item).unwrap().unwrap()));
  }

  void detach() noexcept override {
    if (input) input->detach();
  }

  StreamInput<T> input;
  Func           map;
};

template <class T, class A, class Func> struct StreamFold final : PromiseNode<A> {
  template <class F>
  StreamFold(StreamInput<T> source, A &&seed, F &&fn)
      : input(std::move(source)), state(std::move(seed)), combine(std::forward<F>(fn)) {}

  Option<A> poll(const PromiseContext &cx) override {
    while (input) {
      auto item = input->poll_next(cx, budget);
      if (!item) return none;
      if (!item.unwrap()) break;
      state = combine.unwrap()(std::move(state).unwrap(), std::move(item).unwrap().unwrap());
    }
    input.reset();
    combine = none;
    return state.take();
  }

  StreamInput<T> input;
  StreamBudget   budget;
  Option<A>      state;
  Option<Func>   combine;
};

} // namespace _
} // namespace xpp

#endif // XPP_STREAM_TRANSFORM_H
