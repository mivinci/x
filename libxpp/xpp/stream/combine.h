/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_COMBINE_H
#define XPP_STREAM_COMBINE_H

#include <cstddef>
#include <stdexcept>
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise/combinators.h>
#include <xpp/stream/core.h>

namespace xpp {
namespace _ {

template <class T> struct StreamCombineBranch {
  explicit StreamCombineBranch(StreamInput<T> input) : source(std::move(input)) {}

  StreamStep<T> poll(RacePoll &progress) {
    auto step =
      progress.poll_branch([&](const PromiseContext &cx) { return source->poll_next(cx, budget); });
    if (step && !step.unwrap()) source.reset();
    return step;
  }

  void detach() noexcept {
    if (source) source->detach();
  }

  StreamInput<T> source;
  StreamBudget   budget;
};

template <class T> class StreamMerge final : public StreamSource<T> {
public:
  StreamMerge(StreamInput<T> first, StreamInput<T> second)
      : m_branches{StreamCombineBranch<T>(std::move(first)),
                   StreamCombineBranch<T>(std::move(second))} {}

  StreamStep<T> poll_next(const PromiseContext &cx, StreamBudget &) override {
    RacePoll progress(cx);
    for (size_t i = 0; i < kBranches; ++i) {
      const auto current = m_preferred ^ i;
      if (!m_branches[current].source) continue;
      if (!cx.has_budget()) {
        m_preferred = current;
        return none;
      }
      auto item = m_branches[current].poll(progress);
      if (item && item.unwrap()) {
        m_preferred = current ^ 1;
        m_branches[m_preferred].detach();
        return item;
      }
    }
    if (!m_branches[0].source && !m_branches[1].source) return Option<T>(none);
    return progress.pending();
  }

  void detach() noexcept override {
    for (auto &branch : m_branches)
      branch.detach();
  }

private:
  static const size_t kBranches = 2;

  StreamCombineBranch<T> m_branches[kBranches];
  size_t                 m_preferred = 0;
};

template <class A, class B> class StreamZip final : public StreamSource<std::pair<A, B>> {
public:
  using Item = std::pair<A, B>;

  StreamZip(StreamInput<A> first, StreamInput<B> second)
      : m_left(std::move(first)), m_right(std::move(second)) {}

  StreamStep<Item> poll_next(const PromiseContext &cx, StreamBudget &) override {
    // A stream that already returned EOF released its source before zip.
    if (!m_left.source || !m_right.source) return Option<Item>(none);
    RacePoll progress(cx);
    // A deep filter on either side may spend the entire turn. Give
    // the other input the first poll next time, including an early EOF.
    for (unsigned i = 0; i < 2; ++i) {
      bool right = i == 0 ? m_right_first : !m_right_first;
      if (right ? m_b.is_some() : m_a.is_some()) continue;
      if (!cx.has_budget()) {
        m_right_first = right;
        return none;
      }
      if (right ? !pull(progress, m_right, m_b) : !pull(progress, m_left, m_a))
        return Option<Item>(none);
    }
    m_right_first = false;
    if (!m_a || !m_b) return progress.pending();
    Item pair(std::move(m_a).unwrap(), std::move(m_b).unwrap());
    m_a = none;
    m_b = none;
    return Option<Item>(std::move(pair));
  }

  void detach() noexcept override {
    m_left.detach();
    m_right.detach();
  }

private:
  template <class T>
  static bool pull(RacePoll &progress, StreamCombineBranch<T> &branch, Option<T> &item) {
    auto step = branch.poll(progress);
    if (!step) return true;
    if (!step.unwrap()) return false;
    item = std::move(step).unwrap();
    return true;
  }

  StreamCombineBranch<A> m_left;
  StreamCombineBranch<B> m_right;
  Option<A>              m_a;
  Option<B>              m_b;
  bool                   m_right_first = false;
};

} // namespace _

namespace stream {

/// Interleave two streams, alternating priority when both are ready.
template <class T> Stream<T> merge(Stream<T> &&first, Stream<T> &&second) {
  if (&first == &second) XPP_THROW_AS(std::logic_error, "cannot merge a stream with itself");
  _::StreamAccess::check(first);
  _::StreamAccess::check(second);
  return _::make_stream<T, _::StreamMerge<T>>(_::StreamAccess::take(first),
                                              _::StreamAccess::take(second));
}

/// Pair items in order, ending and releasing both inputs at the first EOF.
template <class A, class B> Stream<std::pair<A, B>> zip(Stream<A> &&first, Stream<B> &&second) {
  if (static_cast<const void *>(&first) == static_cast<const void *>(&second))
    XPP_THROW_AS(std::logic_error, "cannot zip a stream with itself");
  _::StreamAccess::check(first);
  _::StreamAccess::check(second);
  return _::make_stream<std::pair<A, B>, _::StreamZip<A, B>>(_::StreamAccess::take(first),
                                                             _::StreamAccess::take(second));
}

} // namespace stream
} // namespace xpp

#endif // XPP_STREAM_COMBINE_H
