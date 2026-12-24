/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * enum.h - Type-safe tagged union for exactly one of N types.
 *
 * C++11-compatible replacement for std::variant.
 */

#ifndef XPP_ENUM_H
#define XPP_ENUM_H

#include <cstddef>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

#include <xpp/panic.h>

namespace xpp {

/**
 * @brief Index-based tag for in-place constructing the N-th alternative.
 *
 * Analogous to std::in_place_index_t<N>. Used to disambiguate constructor
 * overloads when types alone are insufficient (e.g. Enum<int, int>).
 *
 * Usage:
 *   Enum<int, int> a(InPlaceIndex<0>{}, 42);  // first int
 *   Enum<int, int> b(InPlaceIndex<1>{}, 42);  // second int
 */
template <size_t N> struct InPlaceIndex {
  static constexpr size_t k_value = N;
};

} // namespace xpp

namespace xpp {
namespace _ {

template <size_t I, class T, class... Types> struct TypeIndex;
template <size_t I, class T, class First, class... Rest> struct TypeIndex<I, T, First, Rest...> {
  static constexpr size_t k_value =
    std::is_same<T, First>::value ? I : TypeIndex<I + 1, T, Rest...>::k_value;
};
template <size_t I, class T> struct TypeIndex<I, T> {
  static constexpr size_t k_value = I;
};

// Visit the active alternative of a Enum by its runtime index.
// fn(ptr) is invoked exactly once with a typed pointer to the live
// object (T* or const T*, mirroring the constness of `storage`); the
// recursion bottoms out at the matching index. fn should return void.
//
// `PointerCast` carries the constness from Storage through to T so
// reinterpret_cast<T*>(&storage) doesn't silently strip const when
// the dispatcher is called from a const context (e.g. copy_from).
template <class T, class Storage> struct PointerCast {
  using Type = typename std::conditional<std::is_const<Storage>::value, const T *, T *>::type;
};

template <class Tuple, size_t N> struct VisitByIndex {
  template <class Fn, class Storage> static void run(size_t i, Storage &storage, Fn &&fn) {
    if (i == N - 1) {
      using T = typename std::tuple_element<N - 1, Tuple>::type;
      using P = typename PointerCast<T, Storage>::Type;
      fn(reinterpret_cast<P>(&storage));
      return;
    }
    VisitByIndex<Tuple, N - 1>::run(i, storage, std::forward<Fn>(fn));
  }
};
template <class Tuple> struct VisitByIndex<Tuple, 0> {
  template <class Fn, class Storage> static void run(size_t, Storage &, Fn &&) {}
};

// Functor-style visitors used by Enum. Generic lambdas (C++14)
// would express these in three lines each; explicit functors keep
// libx++ buildable on C++11 toolchains.

struct DestroyVisitor {
  template <class T> void operator()(T *p) const noexcept(noexcept(p->~T())) {
    p->~T();
  }
};

template <class Storage> struct CopyConstructVisitor {
  Storage                *dst;
  template <class T> void operator()(const T *src) const {
    new (dst) T(*src);
  }
};

template <class Storage> struct MoveConstructVisitor {
  Storage                *dst;
  template <class T> void operator()(T *src) const {
    new (dst) T(std::move(*src));
  }
};

} // namespace _

/**
 * @brief Type-safe tagged union holding exactly one of Types...
 *
 * No default state. If replacing the value throws during construction,
 * index() returns sizeof...(Types) until the next successful assignment.
 *
 * Usage:
 *   Enum<int, float> a(42);       // holds int
 *   Enum<int, float> b(3.14f);    // holds float
 *   a.is<int>();                    // true
 *   a.get<int>();                   // 42
 */
template <class... Types> class Enum {
  static constexpr size_t k_count = sizeof...(Types);
  static_assert(k_count >= 2, "Enum requires at least two types");
  using Tuple = std::tuple<Types...>;

public:
  /** Construct from a value of one of the Types. */
  template <class T,
            class = typename std::enable_if<
              (_::TypeIndex<0, typename std::decay<T>::type, Types...>::k_value < k_count)>::type>
  Enum(T &&val) : m_index(index_of<typename std::decay<T>::type>()) {
    using D = typename std::decay<T>::type;
    new (&m_storage) D(std::forward<T>(val));
  }

  /**
   * @brief Construct the N-th alternative in place from @p args.
   *
   * Disambiguates when multiple Types share the same type (e.g.
   * Enum<int, int>) or when explicit selection is desired.
   *
   * @tparam N     Index into Types... (must be < sizeof...(Types)).
   * @tparam Args  Constructor argument types for the selected type.
   * @param  args  Forwarded to the selected type's constructor.
   *
   * Usage:
   *   Enum<int, double> a(InPlaceIndex<1>{}, 3.5);
   */
  template <size_t N, class... Args> Enum(InPlaceIndex<N>, Args &&...args) : m_index(N) {
    static_assert(N < k_count, "InPlaceIndex out of range");
    using T = typename std::tuple_element<N, Tuple>::type;
    new (&m_storage) T(std::forward<Args>(args)...);
  }

  Enum(const Enum &o) : m_index(o.m_index) {
    copy_from(o);
  }

  Enum(Enum &&o) noexcept(std::is_nothrow_move_constructible<Tuple>::value) : m_index(o.m_index) {
    move_from(std::move(o));
  }

  ~Enum() {
    destroy();
  }

  Enum &operator=(const Enum &o) {
    if (this != &o) {
      // Copy before replacing the active alternative.
      Enum tmp(o);
      *this = std::move(tmp);
    }
    return *this;
  }

  Enum &operator=(Enum &&o) noexcept(std::is_nothrow_move_constructible<Tuple>::value) {
    if (this != &o) {
      destroy();
      // Preserve destroy()'s empty index until construction succeeds.
      move_from(std::move(o));
      m_index = o.m_index;
    }
    return *this;
  }

  /** True if this currently holds type T. */
  template <class T> bool is() const noexcept {
    return index_of<T>() < k_count && m_index == index_of<T>();
  }

  /** True if this currently holds the N-th alternative. */
  template <size_t N> bool is() const noexcept {
    static_assert(N < k_count, "index out of range");
    return m_index == N;
  }

  /**
   * @brief Get reference to the held T.
   *
   * Panics if !is<T>(). For zero-cost access when the caller has already
   * verified the active alternative, use get_unchecked<T>().
   */
  template <class T> T &get() & {
    XPP_ASSERT(is<T>(), "get<T>() on Enum holding a different type");
    return *reinterpret_cast<T *>(&m_storage);
  }

  template <class T> const T &get() const & {
    XPP_ASSERT(is<T>(), "get<T>() on Enum holding a different type");
    return *reinterpret_cast<const T *>(&m_storage);
  }

  template <class T> T &&get() && {
    XPP_ASSERT(is<T>(), "get<T>() on Enum holding a different type");
    return std::move(*reinterpret_cast<T *>(&m_storage));
  }

  /**
   * @brief Get reference to the held T without checking. UB if !is<T>().
   *
   * Debug builds assert; release builds elide the check. Caller must
   * ensure is<T>().
   */
  template <class T> T &get_unchecked() & noexcept {
    XPP_DEBUG_ASSERT(is<T>(), "internal: Enum must hold T");
    return *reinterpret_cast<T *>(&m_storage);
  }

  template <class T> const T &get_unchecked() const & noexcept {
    XPP_DEBUG_ASSERT(is<T>(), "internal: Enum must hold T");
    return *reinterpret_cast<const T *>(&m_storage);
  }

  template <class T> T &&get_unchecked() && noexcept {
    XPP_DEBUG_ASSERT(is<T>(), "internal: Enum must hold T");
    return std::move(*reinterpret_cast<T *>(&m_storage));
  }

  /**
   * @brief Get reference to the N-th alternative.
   *
   * Panics if !is<N>(). Use this overload to disambiguate when Types
   * contains duplicates (e.g. Enum<int, int>), where get<T>() is
   * unambiguous only for unique T.
   */
  template <size_t N> typename std::tuple_element<N, Tuple>::type &get() & {
    static_assert(N < k_count, "index out of range");
    XPP_ASSERT(m_index == N, "get<N>() on Enum holding a different alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return *reinterpret_cast<T *>(&m_storage);
  }

  template <size_t N> const typename std::tuple_element<N, Tuple>::type &get() const & {
    static_assert(N < k_count, "index out of range");
    XPP_ASSERT(m_index == N, "get<N>() on Enum holding a different alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return *reinterpret_cast<const T *>(&m_storage);
  }

  template <size_t N> typename std::tuple_element<N, Tuple>::type &&get() && {
    static_assert(N < k_count, "index out of range");
    XPP_ASSERT(m_index == N, "get<N>() on Enum holding a different alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return std::move(*reinterpret_cast<T *>(&m_storage));
  }

  /**
   * @brief Get reference to the N-th alternative without checking.
   *
   * Debug builds assert; release builds elide the check. Caller must
   * ensure is<N>().
   */
  template <size_t N> typename std::tuple_element<N, Tuple>::type &get_unchecked() & noexcept {
    static_assert(N < k_count, "index out of range");
    XPP_DEBUG_ASSERT(m_index == N, "internal: Enum must hold N-th alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return *reinterpret_cast<T *>(&m_storage);
  }

  template <size_t N>
  const typename std::tuple_element<N, Tuple>::type &get_unchecked() const & noexcept {
    static_assert(N < k_count, "index out of range");
    XPP_DEBUG_ASSERT(m_index == N, "internal: Enum must hold N-th alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return *reinterpret_cast<const T *>(&m_storage);
  }

  template <size_t N> typename std::tuple_element<N, Tuple>::type &&get_unchecked() && noexcept {
    static_assert(N < k_count, "index out of range");
    XPP_DEBUG_ASSERT(m_index == N, "internal: Enum must hold N-th alternative");
    using T = typename std::tuple_element<N, Tuple>::type;
    return std::move(*reinterpret_cast<T *>(&m_storage));
  }

  /** Zero-based alternative index, or sizeof...(Types) after a failed replacement. */
  size_t index() const noexcept {
    return m_index;
  }

private:
  template <class T> static constexpr size_t index_of() {
    return _::TypeIndex<0, T, Types...>::k_value;
  }

  void destroy() {
    _::VisitByIndex<Tuple, k_count>::run(m_index, m_storage, _::DestroyVisitor{});
    m_index = k_count;
  }

  void copy_from(const Enum &o) {
    _::VisitByIndex<Tuple, k_count>::run(o.m_index, o.m_storage,
                                         _::CopyConstructVisitor<Storage>{&m_storage});
  }

  void move_from(Enum &&o) {
    _::VisitByIndex<Tuple, k_count>::run(o.m_index, o.m_storage,
                                         _::MoveConstructVisitor<Storage>{&m_storage});
  }

  using Storage = typename std::aligned_union<0, Types...>::type;
  Storage m_storage;
  size_t  m_index;
};

namespace _ {

// Look up handlers by their declared parameter, so an implicit conversion
// (e.g. short to int) cannot silently cover a missing alternative.
template <class R, class Arg> struct MatchSignature {
  using Result = R;
  using Type   = typename std::decay<Arg>::type;
};

template <class R, class C, class Arg> MatchSignature<R, Arg> match_signature(R (C::*)(Arg) const);
template <class R, class C, class Arg> MatchSignature<R, Arg> match_signature(R (C::*)(Arg));
template <class F>
using MatchHandler = decltype(_::match_signature(&std::decay<F>::type::operator()));

template <class T, class... F> struct MatchIndex {
  static constexpr size_t k_value =
    TypeIndex<0, typename std::decay<T>::type, typename MatchHandler<F>::Type...>::k_value;
  static_assert(k_value < sizeof...(F), "match is missing a handler for this alternative type");
};

template <class... Types> struct MatchDistinct;
template <> struct MatchDistinct<> {
  static constexpr size_t k_count = 0;
};
template <class T, class... Rest> struct MatchDistinct<T, Rest...> {
  static constexpr size_t k_count =
    MatchDistinct<Rest...>::k_count + (TypeIndex<0, T, Rest...>::k_value == sizeof...(Rest));
};

template <class Choice, class... F> struct EnumMatch;
template <class... Types, class... F> struct EnumMatch<Enum<Types...>, F...> {
  // Exact coverage plus this count rules out duplicate and extra handlers.
  static_assert(sizeof...(F) == MatchDistinct<typename std::decay<Types>::type...>::k_count,
                "match requires one handler per distinct Enum alternative type");

  using Handlers = std::tuple<F &...>;
  using First    = typename std::tuple_element<0, Handlers>::type;
  using Result   = typename MatchHandler<First>::Result;

  template <size_t I, class E> static Result invoke(E &&value, const Handlers &handlers) {
    // Take cv from the stored object and the value category from the Enum
    // expression. Enum's const accessor alone would lose const rvalues.
    auto &arg     = value.template get_unchecked<I>();
    using T       = typename std::remove_reference<decltype(arg)>::type;
    using Ref     = typename std::conditional<std::is_lvalue_reference<E>::value, T &, T &&>::type;
    auto &handler = std::get<MatchIndex<T, F...>::k_value>(handlers);
    static_assert(std::is_same<Result, typename MatchHandler<decltype(handler)>::Result>::value,
                  "match handlers must have identical return types");
    return handler(std::forward<Ref>(arg));
  }

  template <class E> static Result run(E &&value, const Handlers &handlers, InPlaceIndex<0>) {
    XPP_ASSERT(value.index() == 0, "match on a valueless Enum");
    return invoke<0>(std::forward<E>(value), handlers);
  }

  template <class E, size_t I>
  static Result run(E &&value, const Handlers &handlers, InPlaceIndex<I>) {
    if (value.index() == I) return invoke<I>(std::forward<E>(value), handlers);
    return run(std::forward<E>(value), handlers, InPlaceIndex<I - 1>{});
  }

  static constexpr size_t k_last = sizeof...(Types) - 1;
};

} // namespace _

/**
 * @brief Invoke the typed unary lambda for the active Enum alternative.
 *
 * Supply one handler per distinct type in any order. Parameter types must
 * match exactly apart from cv/ref qualifiers and accept the forwarded value
 * (T&, const T&, T&& or const T&&). All handlers must return the same
 * type, including references or void. A valueless Enum panics.
 */
template <class E, class... F>
auto match(E &&value, F &&...handlers) ->
  typename _::EnumMatch<typename std::decay<E>::type, F...>::Result {
  using Match = _::EnumMatch<typename std::decay<E>::type, F...>;
  return Match::run(std::forward<E>(value), std::tie(handlers...), InPlaceIndex<Match::k_last>{});
}

} // namespace xpp

#endif // XPP_ENUM_H
