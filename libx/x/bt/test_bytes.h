/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_TEST_BYTES_H
#define XBT_TEST_BYTES_H

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <x/base/string.h>

namespace {

// Test fixtures concatenate bencoded literals, arbitrary file bytes and raw
// digests. Keep the lengths explicit even when a field contains embedded NULs.
class TestBytes {
public:
  TestBytes(const char *text = "") : TestBytes(text, std::strlen(text)) {}
  TestBytes(const void *bytes, size_t len) : m_data(xStringCreateLen(bytes, len)) {
    if (!m_data) std::abort();
  }
  TestBytes(size_t len, char byte) : TestBytes(nullptr, len) {
    std::memset(m_data, byte, len);
  }
  TestBytes(const TestBytes &other) : TestBytes(other.data(), other.size()) {}
  TestBytes(TestBytes &&other) noexcept : m_data(other.m_data) {
    other.m_data = nullptr;
  }
  TestBytes &operator=(TestBytes other) noexcept {
    std::swap(m_data, other.m_data);
    return *this;
  }
  ~TestBytes() {
    xStringDestroy(m_data);
  }

  const char *data() const {
    return m_data;
  }
  size_t size() const {
    return xStringLen(m_data);
  }
  char &operator[](size_t i) {
    return m_data[i];
  }
  char operator[](size_t i) const {
    return m_data[i];
  }

  bool operator==(const TestBytes &other) const {
    return xStringEq(m_data, other.m_data);
  }

  TestBytes &operator+=(const TestBytes &other) {
    // Growing xString can relocate its storage before copying the input.
    if (this == &other) return *this += TestBytes(other);
    if (xStringAppendLen(&m_data, other.data(), other.size()) < 0) std::abort();
    return *this;
  }
  friend TestBytes operator+(TestBytes lhs, const TestBytes &rhs) {
    lhs += rhs;
    return lhs;
  }

  TestBytes slice(size_t offset, size_t count = SIZE_MAX) const {
    if (offset > size()) std::abort();
    return TestBytes(data() + offset, std::min(count, size() - offset));
  }
  size_t find(const char *text) const {
    return xStringFindStr(m_data, text);
  }

  void write(size_t offset, const uint8_t *bytes, size_t len) {
    if (offset > SIZE_MAX - len) std::abort();
    if (offset + len > size()) {
      size_t old = size();
      if (xStringAppendLen(&m_data, nullptr, offset + len - old) < 0) std::abort();
      if (offset > old) std::memset(m_data + old, 0, offset - old);
    }
    if (len) std::memcpy(m_data + offset, bytes, len);
  }

  static TestBytes decimal(uint64_t value) {
    TestBytes result;
    if (xStringAppendFormat(&result.m_data, "%" PRIu64, value) < 0) std::abort();
    return result;
  }

private:
  xString m_data;
};

} // namespace

#endif // XBT_TEST_BYTES_H
