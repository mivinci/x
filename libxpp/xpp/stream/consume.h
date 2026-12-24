/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_STREAM_CONSUME_H
#define XPP_STREAM_CONSUME_H

#include <cstddef>
#include <utility>

#include <xpp/promise/combinators.h>
#include <xpp/stream/source.h>
#include <xpp/vec.h>

namespace xpp {
namespace _ {

template <class T, class Func, class Step = ConcurrentStep<StoredResult<Func, T>>>
class StreamForEach final : public PromiseNode<typename Step::Type> {
public:
  using Output = typename Step::Type;
  using Value  = typename FixVoid<Output>::Type;

  template <class F>
  StreamForEach(StreamInput<T> input, size_t limit, F &&fn)
      : m_input(std::move(input)), m_limit(limit), m_fn(std::forward<F>(fn)) {}

  Option<Value> poll(const PromiseContext &cx) override {
    RacePoll progress(cx);
    // Revisit every active operation before pulling. A child can fail
    // while an open source is waiting indefinitely for the next item.
    BranchScan scan(m_cursor, cx, m_limit);
    size_t     i = scan.start;
    while (i < m_active.len() || (m_input && i < m_limit)) {
      if (!scan.allow(i)) return progress.paused(scan);
      // An immediately ready visitor completes the pull that admitted it.
      // An older visitor completing in this turn spends its own credit.
      unsigned before = cx.remaining_budget();
      if (i == m_active.len()) {
        // A self-wake yields to other tasks but can run again before
        // the event loop drains completed workers and their captures.
        if (m_started == StreamBudget::kOperations) {
          m_started = 0;
          if (auto loop = xEventLoopCurrent()) m_refill = BatchRefill::post(loop);
        }
        if (m_refill) {
          if (!progress.poll(m_refill)) return progress.pending(scan);
          m_refill.reset();
        }
        auto item = progress.poll_branch(
          [&](const PromiseContext &ctx) { return m_input->poll_next(ctx, m_budget); });
        if (!item) return progress.pending(scan);
        if (!item.unwrap()) {
          m_input.reset();
          break;
        }
        m_active.push(OwnedSlot(
          promise::allocate<Slot>(nullptr, std::move(item).unwrap().unwrap(), m_fn.unwrap())));
        ++m_started;
      }
      auto result = progress.poll(m_active[i]->child);
      if (!result) {
        ++i;
        continue;
      }
      cx.completed(before);
      m_active.swap_remove(i);
      if (Step::failed(result.unwrap())) {
        if (m_input) m_input->detach();
        m_refill.reset();
        m_active.clear();
        m_input.reset();
        m_fn = none;
        return result;
      }
    }
    if (!m_active.empty()) return progress.pending(scan);
    m_fn = none;
    return Step::done();
  }

private:
  // An asynchronous visitor can borrow the value and the callable.
  // Keep the slot stable across vector growth and swap removal, and
  // destroy the child before releasing either of its dependencies.
  struct Slot {
    Slot(T &&item, Func &fn)
        : value(std::move(item)),
          child(_extract_node(fn(std::move(value)), "stream visitor returned an empty promise")) {}
    T                      value;
    OwnPromiseNode<Output> child;
  };
  using OwnedSlot = Own<Slot, PromiseNodeAllocator>;

  StreamInput<T>       m_input;
  size_t               m_limit;
  unsigned             m_started = 0;
  Option<Func>         m_fn;
  StreamBudget         m_budget;
  ScanCursor           m_cursor;
  OwnPromiseNode<void> m_refill;
  Vec<OwnedSlot>       m_active;
};

} // namespace _
} // namespace xpp

#endif // XPP_STREAM_CONSUME_H
