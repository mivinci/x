/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * bytes.h — Bytes: refcounted immutable byte block with O(1) copy and slice.
 *
 * Modeled after Rust's bytes::Bytes. Complements xpp::String and xpp::Vec as
 * a basic type for byte-oriented data (HTTP bodies, file I/O buffers, etc.).
 *
 * Design:
 *   - Copies are O(1) — reference count increment only.
 *   - Slices are O(1) — adjust offset + length, share the underlying buffer.
 *   - The default-constructed (empty) state holds a null Arc<Impl>.
 *   - sizeof(Bytes) == sizeof(Arc<Impl>) + 2*sizeof(size_t) == 24 on
 *     64-bit (Arc<Impl> is one pointer — see xpp/rc.h / xpp/arc.h).
 *
 * Arc<Impl> (atomic refcount) — Bytes is safe to move across threads.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_BYTES_H
#define XPP_BYTES_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {

/**
 * @brief Immutable, reference-counted byte block.
 *
 * Copies and slices are O(1) — they share the underlying buffer via
 * @ref Arc<Impl>. Use `Bytes` for HTTP body chunks, file I/O buffers,
 * and any byte data that needs cheap slicing or shared ownership.
 *
 * For a growable, uniquely-owned byte buffer, use `Vec<uint8_t>` instead.
 * For a UTF-8 validated byte buffer, use `String` instead.
 *
 * @see Vec     Growable buffer (unique ownership)
 * @see String  UTF-8 validated bytes
 */
class Bytes {
public:
  /* ── Nested types ───────────────────────────────────────────────── */

  /**
   * @brief Internal storage: the byte buffer + atomic refcount.
   *
   * `Bytes` holds a `Arc<Impl>` and an offset/length pair into the
   * Impl's buffer. Slicing just adjusts offset/length — no copy.
   */
  struct Impl {
    Vec<uint8_t> buf;

    Impl() = default;
    explicit Impl(Vec<uint8_t> b) : buf(std::move(b)) {}
  };

  /* ── Construction ───────────────────────────────────────────────── */

  /** @brief Empty bytes. No allocation. */
  Bytes() noexcept : m_impl(none), m_offset(0), m_len(0) {}

  Bytes(const Bytes &)                = default;
  Bytes &operator=(const Bytes &)     = default;
  Bytes(Bytes &&) noexcept            = default;
  Bytes &operator=(Bytes &&) noexcept = default;

  /* ── Factories ─────────────────────────────────────────────────── */

  /** @brief Take ownership of a Vec<uint8_t>. Zero-copy. */
  static Bytes from(Vec<uint8_t> vec) {
    size_t n = vec.len();
    if (n == 0) return Bytes();
    Arc<Impl> impl = Arc<Impl>::make(std::move(vec));
    Bytes     b;
    b.m_impl   = some(std::move(impl));
    b.m_offset = 0;
    b.m_len    = n;
    return b;
  }

  /** @brief Copy bytes from a String (UTF-8 byte view). */
  static Bytes from(String s) {
    Vec<uint8_t> bytes = std::move(s).into_bytes();
    return from(std::move(bytes));
  }

  /** @brief Copy a C string (without the trailing NUL). */
  static Bytes from(const char *s) {
    XPP_ASSERT(s != nullptr, "Bytes::from(nullptr)");
    size_t len = std::strlen(s);
    return from(s, len);
  }

  /** @brief Copy @p len bytes from @p data. */
  static Bytes from(const uint8_t *data, size_t len) {
    return from(copy_bytes(data, len));
  }

  /** @brief Copy @p len bytes from @p data (char* overload). */
  static Bytes from(const char *data, size_t len) {
    return from(reinterpret_cast<const uint8_t *>(data), len);
  }

  /** @brief Explicit-copy factory. Same as `from(data, len)`, but the
   *         name makes the copy visible at the call site. */
  static Bytes copy(const char *data, size_t len) {
    return from(data, len);
  }

  /* ── Observers ─────────────────────────────────────────────────── */

  /** @brief Pointer to the first byte (nullptr if empty). */
  const uint8_t *data() const noexcept {
    const Impl *impl = m_impl.as_deref();
    return impl ? impl->buf.data() + m_offset : nullptr;
  }

  /** @brief Number of bytes. */
  size_t size() const noexcept {
    return m_len;
  }

  /** @brief True if size() == 0. */
  bool empty() const noexcept {
    return m_len == 0;
  }

  /** @brief STL-compatible alias for empty(). */
  bool is_empty() const noexcept {
    return m_len == 0;
  }

  /** @brief Read-only view over the bytes. */
  Span<const uint8_t> as_span() const noexcept {
    return Span<const uint8_t>(data(), m_len);
  }

  /** @brief Byte at @p idx. Debug-checked bounds. */
  uint8_t operator[](size_t idx) const {
    XPP_DEBUG_ASSERT(idx < m_len, "Bytes::operator[]: index %zu out of range (size %zu)", idx,
                     m_len);
    return m_impl.as_deref()->buf.data()[m_offset + idx];
  }

  /* ── Slicing (zero-copy) ───────────────────────────────────────── */

  /**
   * @brief Sub-range starting at @p offset, length @p len.
   *
   * O(1): shares the underlying buffer, adjusts offset/length.
   * Debug-asserts that @p offset + @p len <= size().
   */
  Bytes slice(size_t offset, size_t len) const {
    XPP_DEBUG_ASSERT(offset <= m_len, "Bytes::slice: offset %zu exceeds size %zu", offset, m_len);
    XPP_DEBUG_ASSERT(len <= m_len - offset, "Bytes::slice: offset %zu + len %zu exceeds size %zu",
                     offset, len, m_len);
    Bytes b;
    b.m_impl   = m_impl; // Option copy → Arc clone → refcount++
    b.m_offset = m_offset + offset;
    b.m_len    = len;
    return b;
  }

  /**
   * @brief Sub-range starting at @p offset, to the end.
   *
   * O(1). Debug-asserts that @p offset <= size().
   */
  Bytes slice_from(size_t offset) const {
    XPP_DEBUG_ASSERT(offset <= m_len, "Bytes::slice_from: offset %zu exceeds size %zu", offset,
                     m_len);
    return slice(offset, m_len - offset);
  }

  /* ── Conversion ────────────────────────────────────────────────── */

  /**
   * @brief Copy into a new Vec<uint8_t>.
   *
   * O(n): the returned Vec owns its own buffer, independent of this Bytes.
   */
  Vec<uint8_t> to_vec() const {
    return copy_bytes(data(), m_len);
  }

  /**
   * @brief Decode as UTF-8. Returns Err if the bytes are not valid UTF-8.
   *
   * Delegates to @ref String::from_utf8.
   */
  Result<String, Utf8Error> to_string() const {
    // Copy into a Vec because String::from_utf8 takes ownership of a Vec.
    Vec<uint8_t> v = to_vec();
    return String::from_utf8(std::move(v));
  }

  /**
   * @brief Decode as UTF-8, replacing each invalid byte with U+FFFD.
   *         Always succeeds; output is valid UTF-8 and is intended for display.
   */
  String to_string_lossy() const {
    return String::from_utf8_lossy(as_span());
  }

  /* ── Iterators (raw pointers) ──────────────────────────────────── */

  const uint8_t *begin() const noexcept {
    return data();
  }
  const uint8_t *end() const noexcept {
    return data() + m_len;
  }

  /* ── Comparison ────────────────────────────────────────────────── */

  /** @brief Byte-wise equality. */
  friend bool operator==(const Bytes &a, const Bytes &b) {
    if (a.m_len != b.m_len) return false;
    if (a.m_len == 0) return true;
    return std::memcmp(a.data(), b.data(), a.m_len) == 0;
  }

  friend bool operator!=(const Bytes &a, const Bytes &b) {
    return !(a == b);
  }

private:
  static Vec<uint8_t> copy_bytes(const uint8_t *data, size_t len) {
    Vec<uint8_t> result;
    if (len) {
      result.resize(len, 0);
      std::memcpy(result.data(), data, len);
    }
    return result;
  }

  Option<Arc<Impl>> m_impl;
  size_t            m_offset;
  size_t            m_len;
};

/* ── Static size guarantee ────────────────────────────────────────── */

static_assert(sizeof(Bytes) == sizeof(Arc<Bytes::Impl>) + 2 * sizeof(size_t),
              "Bytes must be Arc<Impl> + offset + len");

} // namespace xpp

#endif // XPP_BYTES_H
