/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * budget.h - Cooperative scheduling checkpoints for the current task.
 */

#ifndef XPP_TASK_BUDGET_H
#define XPP_TASK_BUDGET_H

#include <xpp/promise.h>

namespace xpp {
namespace _ {

class YieldNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (m_yielded) return Void{};
    m_yielded = true;
    cx.reschedule();
    return none;
  }

private:
  bool m_yielded = false;
};

class BudgetNode final : public PromiseNode<void> {
public:
  Option<Void> poll(const PromiseContext &cx) override {
    if (!cx.consume_budget()) return none;
    return Void{};
  }
};

} // namespace _

namespace task {

/// Give other runnable tasks an opportunity to run.
inline Promise<void> yield_now() {
  return Promise<void>(_::OwnPromiseNode<void>(_::promise::allocate<_::YieldNode>(nullptr)));
}

/// Charge one step of a compute loop and yield if the turn is exhausted.
inline Promise<void> consume_budget() {
  return Promise<void>(_::OwnPromiseNode<void>(_::promise::allocate<_::BudgetNode>(nullptr)));
}

} // namespace task
} // namespace xpp

#endif // XPP_TASK_BUDGET_H
