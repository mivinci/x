/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_PAIR_H
#define XPP_PAIR_H

#include <type_traits>
#include <utility>

#include <xpp/meta.h>

namespace xpp {

/// Two values with named members. Reference members borrow existing objects.
template <class A, class B> struct Pair {
  template <class X = A, class Y = B,
            class = typename std::enable_if<std::is_default_constructible<X>::value &&
                                            std::is_default_constructible<Y>::value>::type>
  constexpr Pair() noexcept(std::is_nothrow_default_constructible<A>::value &&
                            std::is_nothrow_default_constructible<B>::value)
      : first(), second() {}

  template <class X, class Y,
            class = typename std::enable_if<_::element_constructible<A, X &&>::value &&
                                            _::element_constructible<B, Y &&>::value>::type>
  constexpr Pair(X &&a, Y &&b) noexcept(std::is_nothrow_constructible<A, X &&>::value &&
                                        std::is_nothrow_constructible<B, Y &&>::value)
      : first(std::forward<X>(a)), second(std::forward<Y>(b)) {}

  A first;
  B second;
};

template <class A, class B,
          class Result = Pair<typename std::decay<A>::type, typename std::decay<B>::type>>
constexpr auto make_pair(A &&a,
                         B &&b) noexcept(std::is_nothrow_constructible<Result, A &&, B &&>::value &&
                                         std::is_nothrow_move_constructible<Result>::value)
  -> decltype(Result(std::forward<A>(a), std::forward<B>(b))) {
  return Result(std::forward<A>(a), std::forward<B>(b));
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
