/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_PAIR_H
#define XPP_PAIR_H

#include <type_traits>
#include <utility>

namespace xpp {

/// Two values with named members. Aggregate initialization also supports
/// borrowed pairs such as the key and value returned by a header iterator.
template <class A, class B> struct Pair {
  A first;
  B second;
};

template <class A, class B,
          class Result = Pair<typename std::decay<A>::type, typename std::decay<B>::type>>
constexpr auto make_pair(A &&a,
                         B &&b) noexcept(noexcept(Result{std::forward<A>(a), std::forward<B>(b)}) &&
                                         std::is_nothrow_move_constructible<Result>::value)
  -> decltype(Result{std::forward<A>(a), std::forward<B>(b)}) {
  return Result{std::forward<A>(a), std::forward<B>(b)};
}

template <class A, class B, class C, class D>
constexpr bool operator==(const Pair<A, B> &left, const Pair<C, D> &right) {
  return left.first == right.first && left.second == right.second;
}

template <class A, class B, class C, class D>
constexpr bool operator!=(const Pair<A, B> &left, const Pair<C, D> &right) {
  return !(left == right);
}

} // namespace xpp

#endif // XPP_PAIR_H
