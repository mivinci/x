/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HASH_H
#define XPP_HASH_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <type_traits>

#include <xpp/panic.h>
#include <xpp/span.h>
#include <xpp/string.h>

namespace xpp {

/// Default key equivalence and strict ordering. Custom policies may also
/// accept a borrowed lookup key in place of either operand.
template <class T> struct Equal {
  bool operator()(const T &a, const T &b) const noexcept(noexcept(a == b)) {
    return a == b;
  }
};

template <class T> struct Less {
  bool operator()(const T &a, const T &b) const noexcept(noexcept(a < b)) {
    return a < b;
  }
};

template <class T> struct Less<T *> : std::less<T *> {};

namespace _ {

// Mix both halves of the word before selecting the bucket and fingerprint.
// In particular, aligned pointers have very little entropy in the low bits.
inline uint64_t mix_hash(uint64_t value) noexcept {
  value ^= value >> 30;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

inline Span<const uint8_t> text_key(const String &text) noexcept {
  return text.as_bytes();
}
inline Span<const uint8_t> text_key(Str text) noexcept {
  return text.as_bytes();
}
inline Span<const uint8_t> text_key(const char *text) noexcept {
  XPP_ASSERT(text, "null text lookup key");
  return {reinterpret_cast<const uint8_t *>(text), std::strlen(text)};
}

struct TextEqual {
  template <class A, class B> bool operator()(const A &a, const B &b) const noexcept {
    const auto x = text_key(a);
    const auto y = text_key(b);
    return x.size() == y.size() && (!x.size() || !std::memcmp(x.data(), y.data(), x.size()));
  }
};

struct TextLess {
  template <class A, class B> bool operator()(const A &a, const B &b) const noexcept {
    const auto   x     = text_key(a);
    const auto   y     = text_key(b);
    const size_t n     = x.size() < y.size() ? x.size() : y.size();
    const int    order = n ? std::memcmp(x.data(), y.data(), n) : 0;
    return order < 0 || (!order && x.size() < y.size());
  }
};

struct TextHash {
  template <class T> uint64_t operator()(const T &key) const noexcept {
    const auto bytes = text_key(key);
    uint64_t   hash  = UINT64_C(14695981039346656037);
    for (uint8_t byte : bytes) {
      hash ^= byte;
      hash *= UINT64_C(1099511628211);
    }
    return mix_hash(hash);
  }
};

} // namespace _

/// Hash policies return an unsigned hash. Equivalent keys (including
/// borrowed views) must have the same hash for the lifetime of an entry.
template <class T, class Enable = void> struct DefaultHash;

template <class T>
struct DefaultHash<
  T, typename std::enable_if<std::is_integral<T>::value || std::is_enum<T>::value>::type> {
  uint64_t operator()(T value) const noexcept {
    return _::mix_hash(static_cast<uint64_t>(value));
  }
};

template <class T> struct DefaultHash<T *> {
  uint64_t operator()(T *value) const noexcept {
    return _::mix_hash(reinterpret_cast<uintptr_t>(value));
  }
};

template <> struct DefaultHash<String> : _::TextHash {};
template <> struct DefaultHash<Str> : _::TextHash {};
template <> struct Equal<String> : _::TextEqual {};
template <> struct Equal<Str> : _::TextEqual {};
template <> struct Less<String> : _::TextLess {};
template <> struct Less<Str> : _::TextLess {};

} // namespace xpp

#endif // XPP_HASH_H
