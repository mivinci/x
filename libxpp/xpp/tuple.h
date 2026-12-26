/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TUPLE_H
#define XPP_TUPLE_H

#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/meta.h>

namespace xpp {

template <class... T> class Tuple;

namespace _ {

template <size_t... Indices> struct IndexSequence {};
template <size_t Count, size_t... Indices>
struct MakeIndexSequence : MakeIndexSequence<Count - 1, Count - 1, Indices...> {};
template <size_t... Indices> struct MakeIndexSequence<0, Indices...> {
  using Type = IndexSequence<Indices...>;
};

template <size_t I, class... T> struct TupleElement {};
template <size_t I, class T, class... Rest>
struct TupleElement<I, T, Rest...> : TupleElement<I - 1, Rest...> {};
template <class T, class... Rest> struct TupleElement<0, T, Rest...> {
  using type = T;
};
template <size_t I, class... T> using TupleAt = typename TupleElement<I, T...>::type;

template <bool...> struct TupleFlags {};
template <bool... B> using TupleAll = std::is_same<TupleFlags<true, B...>, TupleFlags<B..., true>>;

template <class Self, class... Args> struct TupleSelf : std::false_type {};
template <class Self, class Arg>
struct TupleSelf<Self, Arg> : std::is_same<Self, typename std::decay<Arg>::type> {};

// Keep forwarding constructors out of overload resolution for storage copies and moves.
struct TupleInit {};

// The owner and index distinguish repeated elements, including nested empty tuples.
template <class Owner, size_t I, class T, class = void> struct TupleLeaf {
  template <class U = T,
            class   = typename std::enable_if<std::is_default_constructible<U>::value>::type>
  constexpr TupleLeaf() noexcept(std::is_nothrow_default_constructible<T>::value) : value() {}

  template <class U> constexpr TupleLeaf(TupleInit, U &&v) : value(std::forward<U>(v)) {}

  static constexpr T &read(TupleLeaf &leaf) noexcept {
    return leaf.value;
  }
  static constexpr const T &read(const TupleLeaf &leaf) noexcept {
    return leaf.value;
  }

  T value;
};

// Copy and move assignment both write through a borrowed lvalue. The primary
// template keeps assignment deleted when the referent cannot be assigned.
template <class Owner, size_t I, class T>
struct TupleLeaf<Owner, I, T &,
                 typename std::enable_if<std::is_assignable<T &, T &>::value>::type> {
  constexpr TupleLeaf(TupleInit, T &v) noexcept : value(v) {}
  TupleLeaf(const TupleLeaf &) = default;
  TupleLeaf &
  operator=(const TupleLeaf &other) noexcept(std::is_nothrow_assignable<T &, T &>::value) {
    value = other.value;
    return *this;
  }

  static constexpr T &read(const TupleLeaf &leaf) noexcept {
    return leaf.value;
  }

  T &value;
};

template <class Owner, size_t I, class T>
struct TupleLeaf<
  Owner, I, T,
  typename std::enable_if<std::is_empty<T>::value && !is_final<T>::value &&
                          !std::is_const<T>::value && !std::is_volatile<T>::value>::type>
    : private T {
  TupleLeaf() = default;
  template <class U> constexpr TupleLeaf(TupleInit, U &&v) : T(std::forward<U>(v)) {}

  static constexpr T &read(TupleLeaf &leaf) noexcept {
    return leaf;
  }
  static constexpr const T &read(const TupleLeaf &leaf) noexcept {
    return leaf;
  }
};

template <class Owner, class Indices> struct TupleStorage;
template <class... T, size_t... I>
struct TupleStorage<Tuple<T...>, IndexSequence<I...>> : TupleLeaf<Tuple<T...>, I, T>... {
  TupleStorage() = default;
  template <class... U>
  constexpr TupleStorage(TupleInit init, U &&...values)
      : TupleLeaf<Tuple<T...>, I, T>(init, std::forward<U>(values))... {}
};

} // namespace _

/// Fixed-size, heterogeneous values stored inline. Reference elements borrow their referents.
template <class... T>
class Tuple
    : private _::TupleStorage<Tuple<T...>, typename _::MakeIndexSequence<sizeof...(T)>::Type> {
  using Storage = _::TupleStorage<Tuple, typename _::MakeIndexSequence<sizeof...(T)>::Type>;

  template <size_t I, class... U> friend constexpr _::TupleAt<I, U...> &get(Tuple<U...> &) noexcept;
  template <size_t I, class... U>
  friend constexpr const _::TupleAt<I, U...> &get(const Tuple<U...> &) noexcept;

public:
  Tuple() = default;

  template <class... U,
            class = typename std::enable_if<sizeof...(U) != 0 && sizeof...(U) == sizeof...(T) &&
                                            !_::TupleSelf<Tuple, U...>::value>::type,
            class = typename std::enable_if<
              _::TupleAll<_::element_constructible<T, U &&>::value...>::value>::type>
  explicit constexpr Tuple(U &&...values) noexcept(
    _::TupleAll<std::is_nothrow_constructible<T, U &&>::value...>::value)
      : Storage(_::TupleInit{}, std::forward<U>(values)...) {}
};

template <size_t I, class... T> constexpr _::TupleAt<I, T...> &get(Tuple<T...> &tuple) noexcept {
  return _::TupleLeaf<Tuple<T...>, I, _::TupleAt<I, T...>>::read(tuple);
}
template <size_t I, class... T>
constexpr const _::TupleAt<I, T...> &get(const Tuple<T...> &tuple) noexcept {
  return _::TupleLeaf<Tuple<T...>, I, _::TupleAt<I, T...>>::read(tuple);
}
template <size_t I, class... T> constexpr _::TupleAt<I, T...> &&get(Tuple<T...> &&tuple) noexcept {
  return static_cast<_::TupleAt<I, T...> &&>(xpp::get<I>(tuple));
}
template <size_t I, class... T>
constexpr const _::TupleAt<I, T...> &&get(const Tuple<T...> &&tuple) noexcept {
  return static_cast<const _::TupleAt<I, T...> &&>(xpp::get<I>(tuple));
}

template <class... T, class Result = Tuple<typename std::decay<T>::type...>>
constexpr auto
make_tuple(T &&...values) noexcept(std::is_nothrow_constructible<Result, T &&...>::value &&
                                   std::is_nothrow_move_constructible<Result>::value)
  -> decltype(Result(std::forward<T>(values)...)) {
  return Result(std::forward<T>(values)...);
}

namespace _ {

template <class A, class B>
constexpr bool tuple_equal(const A &, const B &, IndexSequence<>) noexcept {
  return true;
}
template <class A, class B, size_t I, size_t... Rest>
constexpr bool tuple_equal(const A &a, const B &b, IndexSequence<I, Rest...>) {
  return static_cast<bool>(xpp::get<I>(a) == xpp::get<I>(b)) &&
         tuple_equal(a, b, IndexSequence<Rest...>{});
}

template <class A, class B>
using TupleEquality =
  std::integral_constant<bool, noexcept(static_cast<bool>(std::declval<const A &>() ==
                                                          std::declval<const B &>()))>;

} // namespace _

template <class... A, class... B, class Nothrow = _::TupleAll<_::TupleEquality<A, B>::value...>>
constexpr bool operator==(const Tuple<A...> &a, const Tuple<B...> &b) noexcept(Nothrow::value) {
  return _::tuple_equal(a, b, typename _::MakeIndexSequence<sizeof...(A)>::Type{});
}

template <class... A, class... B>
constexpr auto operator!=(const Tuple<A...> &a,
                          const Tuple<B...> &b) noexcept(noexcept(a == b)) -> decltype(!(a == b)) {
  return !(a == b);
}

} // namespace xpp

namespace std {
template <class... T>
struct tuple_size<xpp::Tuple<T...>> : integral_constant<size_t, sizeof...(T)> {};
template <size_t I, class... T>
struct tuple_element<I, xpp::Tuple<T...>> : xpp::_::TupleElement<I, T...> {};
} // namespace std

#endif // XPP_TUPLE_H
