/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * void.h - Void placeholder and FixVoid type mapping.
 *
 * C++ forbids storing, passing, or returning `void` as a value.
 * Void is a unit type that stands in for void in generic code.
 * FixVoid<T>::Type maps T→T, void→Void so templates can uniformly
 * operate on "the value of a Promise<void>" etc.
 *
 * C++11-compatible.
 */

#ifndef XPP_VOID_H
#define XPP_VOID_H

#include <type_traits>
#include <utility>

namespace xpp {

/**
 * @brief Unit type representing void as a storable value.
 */
struct Void {};

template <class T> struct FixVoid {
  using Type = T;
};
template <> struct FixVoid<void> {
  using Type = Void;
};

namespace _voidwrap {

template <class U, class Func, class... Args>
typename std::enable_if<!std::is_void<U>::value, U>::type call(Func &fn, Args &&...args) {
  return fn(std::forward<Args>(args)...);
}

template <class U, class Func, class... Args>
typename std::enable_if<std::is_void<U>::value, Void>::type call(Func &fn, Args &&...args) {
  fn(std::forward<Args>(args)...);
  return Void{};
}

} // namespace _voidwrap

} // namespace xpp

#endif // XPP_VOID_H
