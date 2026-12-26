/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_CALLBACK_H
#define XPP_HTTP_CALLBACK_H

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/promise/allocator.h>

namespace xpp {
namespace http {

/// An owning HTTP callback. Each copy owns a copy of the callable, including
/// its mutable captures. Calls run synchronously on the caller's thread.
/// Moving empties the source. Resetting or dropping destroys the target.
/// Calling an empty callback panics.
template <class Signature> class Callback;

template <class R, class... Args> class Callback<R(Args...)> {
  // Large, over-aligned and potentially throwing moves use one allocation.
  // The promise allocator also handles extended alignment in C++11.
  template <class T> struct Indirect {
    template <class F>
    explicit Indirect(F &&fn)
        : target(xpp::_::promise::allocate<T>(nullptr, std::forward<F>(fn))) {}
    Indirect(const Indirect &other) : Indirect(static_cast<const T &>(*other.target)) {}
    Indirect(Indirect &&) noexcept = default;

    R operator()(Args &&...args) {
      return static_cast<R>((*target)(std::forward<Args>(args)...));
    }

    Own<T, xpp::_::PromiseNodeAllocator> target;
  };

  struct Ops {
    R (*call)(void *, Args &&...);
    void (*copy)(void *, void *);
    void (*move)(void *, void *);
    void (*destroy)(void *);
  };

  template <class T> struct Target {
    static T &get(void *p) noexcept {
#if defined(__cpp_lib_launder)
      return *std::launder(static_cast<T *>(p));
#else
      return *static_cast<T *>(p);
#endif
    }
    static R call(void *p, Args &&...args) {
      return static_cast<R>(get(p)(std::forward<Args>(args)...));
    }
    static void copy(void *dst, void *src) {
      const T &value = get(src);
      ::new (dst) T(value);
    }
    static void move(void *dst, void *src) noexcept {
      T &value = get(src);
      ::new (dst) T(std::move(value));
      value.~T();
    }
    static void destroy(void *p) noexcept {
      get(p).~T();
    }
  };

  template <class F> static bool is_null(const F &) {
    return false;
  }
  template <class F> static bool is_null(F *fn) {
    return fn == nullptr;
  }

public:
  Callback() noexcept = default;
  Callback(std::nullptr_t) noexcept {}

  template <class F, class T = typename std::decay<F>::type,
            class   = typename std::enable_if<!std::is_same<T, Callback>::value>::type,
            class U = decltype(std::declval<T &>()(std::declval<Args>()...)),
            class   = typename std::enable_if<std::is_copy_constructible<T>::value>::type,
            class   = typename std::enable_if<std::is_void<R>::value ||
                                              std::is_convertible<U, R>::value>::type>
  Callback(F &&fn) {
    if (is_null(fn)) return;
    using Stored =
      typename std::conditional<sizeof(T) <= sizeof(m_storage) && alignof(T) <= alignof(void *) &&
                                  std::is_nothrow_move_constructible<T>::value,
                                T, Indirect<T>>::type;
    using OpsFor             = Target<Stored>;
    static constexpr Ops ops = {OpsFor::call, OpsFor::copy, OpsFor::move, OpsFor::destroy};
    ::new (m_storage) Stored(std::forward<F>(fn));
    m_ops = &ops;
  }

  Callback(const Callback &other) : m_ops(other.m_ops) {
    if (m_ops) m_ops->copy(m_storage, other.m_storage);
  }
  Callback(Callback &&other) noexcept {
    *this = std::move(other);
  }
  ~Callback() {
    reset();
  }

  Callback &operator=(const Callback &other) {
    if (this != &other) *this = Callback(other);
    return *this;
  }
  Callback &operator=(Callback &&other) noexcept {
    if (this != &other) {
      reset();
      auto *ops   = other.m_ops;
      other.m_ops = nullptr;
      if (ops) ops->move(m_storage, other.m_storage);
      m_ops = ops;
    }
    return *this;
  }

  void reset() noexcept {
    auto *ops = m_ops;
    m_ops     = nullptr;
    if (ops) ops->destroy(m_storage);
  }

  explicit operator bool() const noexcept {
    return m_ops != nullptr;
  }
  bool operator==(std::nullptr_t) const noexcept {
    return !m_ops;
  }
  bool operator!=(std::nullptr_t) const noexcept {
    return m_ops != nullptr;
  }
  friend bool operator==(std::nullptr_t, const Callback &fn) noexcept {
    return !fn;
  }
  friend bool operator!=(std::nullptr_t, const Callback &fn) noexcept {
    return fn.m_ops != nullptr;
  }

  R operator()(Args... args) const {
    if (!m_ops) XPP_PANIC("called an empty HTTP callback");
    return m_ops->call(m_storage, std::forward<Args>(args)...);
  }

private:
  alignas(void *) mutable unsigned char m_storage[3 * sizeof(void *)];
  const Ops *m_ops = nullptr;
};

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_CALLBACK_H
