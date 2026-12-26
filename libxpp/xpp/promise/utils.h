/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/utils.h — Promise helper utilities (iterators, retry, timeout, etc.)
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_PROMISE_UTILS_H
#define XPP_PROMISE_UTILS_H

#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/panic.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>

namespace xpp {

/* ── try_next ──────────────────────────────────────────────────────── */

/**
 * @brief Try items one by one with an async function; return first success.
 *
 * fn(item) must return `Promise<Result<T,E>>` where Result has `.is_ok()`.
 * Returns the first ok result, or the last error if all fail.
 *
 * Calling the returned object starts the first attempt immediately. The
 * promise owns the items and function for the duration of every attempt.
 * Supply at least one candidate. An empty sequence is fatal by default
 * and throws std::invalid_argument with XPP_HAS_EXCEPTIONS.
 */
template <class Items, class Func> struct TryNext {
  using Item  = decltype(std::declval<Items &>()[0]);
  using P     = decltype(std::declval<Func &>()(std::declval<Item>()));
  using Value = typename P::ValueType;

  Items  items;
  size_t idx;
  Func   fn;

  P operator()() {
    if (idx >= items.size()) XPP_THROW_AS(std::invalid_argument, "try_next requires a candidate");
    size_t first = idx;
    idx          = items.size();
    auto *node   = _::promise::allocate<Attempts>(nullptr, std::move(items), first, std::move(fn));
    return P(_::OwnPromiseNode<Value>(node));
  }

private:
  // Keep the callable and its arguments at stable addresses. A deferred
  // attempt can borrow either one, including a coroutine lambda's closure.
  class Attempts final : public _::PromiseNode<Value> {
  public:
    Attempts(Items &&items, size_t first, Func &&fn)
        : m_items(std::move(items)), m_index(first), m_fn(std::move(fn)) {
      start();
    }

    Option<Value> poll(const PromiseContext &cx) override {
      for (unsigned count = 0; count < 64; ++count) {
        if (!m_current) start();
        auto result = m_current->poll(cx);
        if (!result || result.unwrap().is_ok() || m_index == m_items.size()) return result;
        m_current.reset();
      }
      // A long list of immediately failing candidates must give other
      // scheduled tasks a turn, including a caller cancelling this one.
      cx.reschedule();
      return none;
    }

  private:
    void start() {
      m_current = _::_extract_node(m_fn(m_items[m_index++]), "try_next received an empty promise");
    }

    Items                    m_items;
    size_t                   m_index;
    Func                     m_fn;
    _::OwnPromiseNode<Value> m_current;
  };
};

/// Copy lvalues, or transfer ownership of rvalues into the operation.
template <class Items, class Func>
TryNext<typename std::decay<Items>::type, typename std::decay<Func>::type> try_next(Items &&items,
                                                                                    Func  &&fn) {
  return {std::forward<Items>(items), 0, std::forward<Func>(fn)};
}

} // namespace xpp

#endif // XPP_PROMISE_UTILS_H
