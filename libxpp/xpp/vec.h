/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * vec.h — Vec<T, Alloc>: contiguous growable array.
 *
 * Modeled after Rust's std::vec::Vec, built on xpp's allocator protocol.
 * Replaces std::vector<T> for all xpp-owned code paths.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_VEC_H
#define XPP_VEC_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/compressed_pair.h>
#include <xpp/meta.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/span.h>

namespace xpp {

template <class T, class Alloc = GlobalAllocator> class Vec {
  static_assert(!std::is_const<T>::value, "Vec<T>: T must not be const");
  static_assert(std::is_nothrow_move_constructible<Alloc>::value &&
                  std::is_nothrow_move_assignable<Alloc>::value,
                "Vec<T, Alloc>: Allocator must be nothrow movable");

  struct RawStorage {
    T     *ptr;
    size_t len;
    size_t cap;
  };

public:
  using value_type     = T;
  using allocator_type = Alloc;

  /* ── Construction ────────────────────────────────────────────────── */

  Vec() noexcept(std::is_nothrow_default_constructible<Alloc>::value) = default;

  explicit Vec(Alloc alloc) noexcept(std::is_nothrow_move_constructible<Alloc>::value)
      : m_data(RawStorage{nullptr, 0, 0}, std::move(alloc)) {}

  explicit Vec(size_t capacity, Alloc alloc = Alloc{})
      : m_data(RawStorage{nullptr, 0, 0}, std::move(alloc)) {
    if (capacity > 0) {
      auto r = try_reserve(capacity);
      XPP_ASSERT(r.is_ok(), "Vec(capacity): OOM");
    }
  }

  // Complete construction before copying elements so ~Vec releases a
  // partially built buffer if a callback or another element throws.
  Vec(const Vec &other) : Vec(other.allocator()) {
    *this = other;
  }

  Vec(Vec &&other) noexcept(std::is_nothrow_move_constructible<Alloc>::value)
      : m_data(RawStorage{other.ptr(), other.len(), other.capacity()},
               std::move(other.allocator())) {
    other.ptr_() = nullptr;
    other.len_() = 0;
    other.cap_() = 0;
  }

  ~Vec() {
    destroy_range(0, len());
    dealloc_buffer();
  }

  Vec &operator=(const Vec &other) {
    if (this != &other) {
      clear();
      auto r = try_reserve(other.len());
      XPP_ASSERT(r.is_ok(), "Vec copy=: OOM");
      for (size_t i = 0; i < other.len(); ++i) {
        ::new (ptr() + i) T(other[i]);
        ++len_();
      }
    }
    return *this;
  }

  Vec &operator=(Vec &&other) noexcept(std::is_nothrow_move_assignable<Alloc>::value) {
    if (this != &other) {
      release_buffer();
      m_data = _::CompressedPair<RawStorage, Alloc>(
        RawStorage{other.ptr(), other.len(), other.capacity()}, std::move(other.allocator()));
      other.ptr_() = nullptr;
      other.len_() = 0;
      other.cap_() = 0;
    }
    return *this;
  }

  /* ── Borrowing ───────────────────────────────────────────────────── */

  Span<T> as_span() {
    return Span<T>(ptr(), len());
  }
  Span<const T> as_span() const {
    return Span<const T>(cptr(), len());
  }

  const T *data() const noexcept {
    return cptr();
  }
  T *data() noexcept {
    return ptr();
  }

  /* ── Capacity ────────────────────────────────────────────────────── */

  size_t len() const noexcept {
    return m_data.first().len;
  }
  /** Equivalent to len() — provided for generic code compatibility
   *  with templates that expect size(). */
  size_t size() const noexcept {
    return len();
  }
  size_t capacity() const noexcept {
    return m_data.first().cap;
  }
  bool empty() const noexcept {
    return len() == 0;
  }

  void reserve(size_t additional) {
    auto r = try_reserve(additional);
    XPP_ASSERT(r.is_ok(), "Vec::reserve: OOM");
  }

  Result<void, AllocError> try_reserve(size_t additional) {
    if (additional > max_capacity() - len()) return err(AllocError{});
    size_t required = len() + additional;
    if (required <= capacity()) return ok;
    return reallocate(required);
  }

  void shrink_to_fit() {
    auto r = try_shrink_to_fit();
    XPP_ASSERT(r.is_ok(), "Vec::shrink_to_fit: OOM");
  }

  Result<void, AllocError> try_shrink_to_fit() {
    if (capacity() <= len()) return ok;

    if (len() == 0) {
      release_buffer();
      ptr_() = nullptr;
      cap_() = 0;
      return ok;
    }

    return reallocate(len());
  }

  /* ── Element Access ──────────────────────────────────────────────── */

  T &operator[](size_t index) {
    XPP_DEBUG_ASSERT(index < len(), "index=%zu len=%zu", index, len());
    return ptr()[index];
  }
  const T &operator[](size_t index) const {
    XPP_DEBUG_ASSERT(index < len(), "index=%zu len=%zu", index, len());
    return cptr()[index];
  }

  Option<T &> get(size_t index) {
    return (index < len()) ? Option<T &>(ptr()[index]) : Option<T &>(none);
  }
  Option<const T &> get(size_t index) const {
    return (index < len()) ? Option<const T &>(cptr()[index]) : Option<const T &>(none);
  }

  Option<T &> first() {
    return (len() > 0) ? Option<T &>(ptr()[0]) : Option<T &>(none);
  }
  Option<const T &> first() const {
    return (len() > 0) ? Option<const T &>(cptr()[0]) : Option<const T &>(none);
  }
  Option<T &> last() {
    return (len() > 0) ? Option<T &>(ptr()[len() - 1]) : Option<T &>(none);
  }
  Option<const T &> last() const {
    return (len() > 0) ? Option<const T &>(cptr()[len() - 1]) : Option<const T &>(none);
  }

  /* ── Mutation ────────────────────────────────────────────────────── */

  void push(const T &value) {
    auto r = try_push(value);
    XPP_ASSERT(r.is_ok(), "OOM");
  }

  void push(T &&value) {
    auto r = try_push(std::move(value));
    XPP_ASSERT(r.is_ok(), "OOM");
  }

  Result<void, AllocError> try_push(const T &value) {
    return push_value(value);
  }

  Result<void, AllocError> try_push(T &&value) {
    return push_value(std::move(value));
  }

  void push_unchecked(T &&value) {
    XPP_DEBUG_ASSERT(len() < capacity(), "push_unchecked: not enough capacity (len=%zu cap=%zu)",
                     len(), capacity());
    ::new (ptr() + len()) T(std::move(value));
    ++len_();
  }

  Option<T> pop() {
    if (len() == 0) return none;
    size_t last = len() - 1;
    T      val(std::move(ptr()[last]));
    ptr()[last].~T();
    len_() = last;
    return Option<T>(std::move(val));
  }

  void clear() {
    destroy_range(0, len());
    len_() = 0;
  }

  void truncate(size_t new_len) {
    if (new_len < len()) {
      destroy_range(new_len, len());
      len_() = new_len;
    }
  }

  /* ── Resize ──────────────────────────────────────────────────────── */

  void resize(size_t new_len, const T &fill) {
    auto r = try_resize(new_len, fill);
    XPP_ASSERT(r.is_ok(), "Vec::resize: OOM");
  }

  Result<void, AllocError> try_resize(size_t new_len, const T &fill) {
    if (new_len > len()) {
      auto *source = std::addressof(fill);
      if (new_len > capacity()) {
        auto r = grow_for_value(new_len, source);
        if (r.is_err()) return r;
      }
      // A trivial fill can publish its length once. Updating it for each
      // byte prevents a bulk fill when the input may alias this vector.
      if (std::is_trivially_copy_constructible<T>::value) {
        std::uninitialized_fill_n(ptr() + len(), new_len - len(), *source);
        len_() = new_len;
        return ok;
      }
      while (len() < new_len) {
        ::new (ptr() + len()) T(*source);
        ++len_();
      }
    } else if (new_len < len()) {
      truncate(new_len);
    }
    return ok;
  }

  /* ── Append ──────────────────────────────────────────────────────── */

  void extend_from_slice(Span<const T> slice) {
    auto r = try_extend_from_slice(slice);
    XPP_ASSERT(r.is_ok(), "Vec::extend_from_slice: OOM");
  }

  Result<void, AllocError> try_extend_from_slice(Span<const T> slice) {
    if (slice.empty()) return ok;
    if (slice.size() > max_capacity() - len()) return err(AllocError{});

    const size_t old_len  = len();
    const size_t required = old_len + slice.size();
    const T     *source   = slice.data();
    if (required > capacity()) {
      auto r = grow_for_value(growth_capacity(required), source);
      if (r.is_err()) return r;
    }

    std::uninitialized_copy_n(source, slice.size(), ptr() + old_len);
    len_() = required;
    return ok;
  }

  void append(Vec &other) {
    auto r = try_append(other);
    XPP_ASSERT(r.is_ok(), "Vec::append: OOM");
  }

  Result<void, AllocError> try_append(Vec &other) {
    XPP_ASSERT(&other != this, "Vec::append: cannot append a Vec to itself");
    if (other.len() == 0) return ok;
    auto r = try_reserve(other.len());
    if (r.is_err()) return r;
    for (size_t i = 0; i < other.len(); ++i) {
      ::new (ptr() + len()) T(std::move(other.ptr()[i]));
      ++len_();
    }
    other.clear();
    return ok;
  }

  /* ── Split ───────────────────────────────────────────────────────── */

  Vec split_off(size_t at) {
    XPP_ASSERT(at <= len(), "split_off: at=%zu len=%zu", at, len());
    size_t tail_len = len() - at;
    Vec    tail(tail_len > 0 ? tail_len : 0, allocator());
    for (size_t i = at; i < len(); ++i) {
      ::new (tail.ptr() + (i - at)) T(std::move(ptr()[i]));
      ++tail.len_();
    }
    truncate(at);
    return tail;
  }

  /* ── Element Removal ─────────────────────────────────────────────── */

  T swap_remove(size_t index) {
    XPP_ASSERT(index < len(), "swap_remove: index=%zu len=%zu", index, len());
    size_t last = len() - 1;
    T      val(std::move(ptr()[index]));
    if (index != last) ptr()[index] = std::move(ptr()[last]);
    ptr()[last].~T();
    --len_();
    return val;
  }

  template <class Pred> void retain(Pred pred) {
    size_t old_len = len();
    size_t write   = 0;
    for (size_t read = 0; read < old_len; ++read) {
      if (pred(ptr()[read])) {
        if (read != write) {
          ptr()[write] = std::move(ptr()[read]);
        }
        ++write;
      }
    }
    destroy_range(write, old_len);
    len_() = write;
  }

  /* ── Iteration ───────────────────────────────────────────────────── */

  T *begin() noexcept {
    return ptr();
  }
  T *end() noexcept {
    return ptr() + len();
  }
  const T *begin() const noexcept {
    return cptr();
  }
  const T *end() const noexcept {
    return cptr() + len();
  }

  /* ── Allocator Access ────────────────────────────────────────────── */

  Alloc &allocator() noexcept {
    return alloc_();
  }
  const Alloc &allocator() const noexcept {
    return alloc_();
  }

private:
  _::CompressedPair<RawStorage, Alloc> m_data;

  /* ── Private field accessors ─────────────────────────────────────── */

  T *&ptr_() {
    return m_data.first().ptr;
  }
  T *ptr() {
    return m_data.first().ptr;
  }
  const T *cptr() const {
    return m_data.first().ptr;
  }
  size_t &len_() {
    return m_data.first().len;
  }
  size_t &cap_() {
    return m_data.first().cap;
  }
  Alloc &alloc_() {
    return m_data.second();
  }
  const Alloc &alloc_() const {
    return m_data.second();
  }

  /* ── Internal helpers ────────────────────────────────────────────── */

  void destroy_range(size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) {
      ptr()[i].~T();
    }
  }

  using Relocatable = std::is_trivial<T>;

  void relocate_construct(T *dst, size_t count, std::true_type) noexcept {
    if (count > 0)
      std::memcpy(static_cast<void *>(dst), static_cast<const void *>(ptr()), count * sizeof(T));
  }

  void relocate_construct(T *dst, size_t count, std::false_type) {
    struct Prefix {
      T     *data;
      size_t built;
      ~Prefix() {
        while (built)
          data[--built].~T();
      }
    } pending{dst, 0};
    while (pending.built < count) {
      ::new (dst + pending.built) T(std::move_if_noexcept(ptr()[pending.built]));
      ++pending.built;
    }
    pending.built = 0; // All elements now belong to the new buffer.
  }

  void destroy_relocated(size_t /*count*/, std::true_type) noexcept {}
  void destroy_relocated(size_t count, std::false_type) noexcept {
    for (size_t i = 0; i < count; ++i)
      ptr()[i].~T();
  }

  void release_buffer() noexcept {
    destroy_relocated(len(), Relocatable{});
    dealloc_buffer();
  }

  void dealloc_buffer() {
    if (ptr() && capacity() > 0) {
      allocator().deallocate(static_cast<void *>(ptr()),
                             Layout::array(capacity() * sizeof(T), alignof(T)));
    }
  }

  static constexpr size_t max_capacity() noexcept {
    return SIZE_MAX / sizeof(T);
  }

  size_t growth_capacity(size_t required) const {
    size_t grown = capacity() > max_capacity() / 2 ? max_capacity() : capacity() * 2;
    if (!grown) grown = 4;
    return grown > required ? grown : required;
  }

  Result<void, AllocError> reallocate(size_t new_cap) {
    if (new_cap > max_capacity()) return err(AllocError{});
    Layout new_layout = Layout::array(new_cap * sizeof(T), alignof(T));
    auto   block      = allocator().allocate(new_layout);
    if (block.is_err()) return Result<void, AllocError>(err, block.unwrap_err());

    auto storage = _::own_block(allocator(), block.unwrap().data(), new_layout);
    relocate_construct(static_cast<T *>(storage.get()), len(), Relocatable{});
    release_buffer();
    ptr_() = static_cast<T *>(storage.release());
    cap_() = new_cap;
    return ok;
  }

  // A push or resize can borrow an element of this very buffer. Rebind
  // the source to its relocated object before using it for construction.
  template <class U> Result<void, AllocError> grow_for_value(size_t new_cap, U *&source) {
    std::less<const T *> less;
    bool                 internal = len() && !less(source, begin()) && less(source, end());
    size_t               index    = internal ? static_cast<size_t>(source - begin()) : 0;
    auto                 result   = reallocate(new_cap);
    if (internal && result.is_ok()) source = ptr() + index;
    return result;
  }

  template <class U> Result<void, AllocError> push_value(U &&value) {
    auto *source = std::addressof(value);
    if (len() == capacity()) {
      if (len() == max_capacity()) return err(AllocError{});
      auto r = grow_for_value(growth_capacity(len() + 1), source);
      if (r.is_err()) return r;
    }
    ::new (ptr() + len()) T(std::forward<U>(*source));
    ++len_();
    return ok;
  }
};

} // namespace xpp

#endif // XPP_VEC_H
