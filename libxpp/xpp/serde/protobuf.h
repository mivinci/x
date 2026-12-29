/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * protobuf.h - Binary proto3 codec for protoc-gen-xpp message types.
 */

#ifndef XPP_SERDE_PROTOBUF_H
#define XPP_SERDE_PROTOBUF_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <type_traits>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/bytes.h>
#include <xpp/enum.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/serde/error.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace xpp {
namespace serde {
namespace protobuf {

/// Generated specializations supply the field numbers and wire representations.
template <class T> struct Codec;

namespace _ {

struct Varint {};
struct ZigZag {};
struct Fixed {};
struct Delimited {};

// Enum requires two alternatives. A one-member oneof has only index 0.
class NoAlternative {
  NoAlternative() {}
};

template <class T> using Bits = typename std::conditional<sizeof(T) == 4, uint32_t, uint64_t>::type;

template <class T> Bits<T> bits(T value) {
  static_assert(sizeof(T) == 4 || sizeof(T) == 8, "unsupported protobuf fixed width");
  Bits<T> result;
  std::memcpy(&result, &value, sizeof(value));
  return result;
}

template <class T> bool is_default(const T &value) {
  return value == T{};
}
// Implicit presence distinguishes negative zero from positive zero.
inline bool is_default(float value) {
  return bits(value) == 0;
}
inline bool is_default(double value) {
  return bits(value) == 0;
}
inline bool is_default(const Bytes &value) {
  return value.empty();
}
inline bool is_default(const String &value) {
  return value.empty();
}

// Count first, then write backwards into the final allocation. In both passes
// a submessage's length is known when we reach its prefix, so each pass
// visits each field once even for nested messages.
class Writer {
public:
  explicit Writer(size_t limit, uint8_t *data = nullptr) : m_left(limit), m_data(data) {}

  size_t left() const {
    return m_left;
  }

  // Map entry fields and selected oneof alternatives include even default values.
  template <class T, class K> bool present(uint32_t key, const T &value, K kind) {
    return put(value, kind) && varint(key);
  }

  template <class T, class K> bool field(uint32_t key, const T &value, K kind) {
    return is_default(value) || present(key, value, kind);
  }

  template <class T, class K> bool field(uint32_t key, const Option<T> &value, K kind) {
    XPP_IF_SOME(item, value) {
      return present(key, *item, kind);
    }
    return true;
  }

  template <size_t I, class T, class K> bool oneof(uint32_t key, const Option<T> &value, K kind) {
    XPP_IF_SOME(active, value) {
      if (active->template is<I>()) return present(key, active->template get<I>(), kind);
    }
    return true;
  }

  template <class T, class K> bool field(uint32_t key, const Vec<T> &values, K kind) {
    for (size_t i = values.len(); i > 0; --i) {
      if (!present(key, values[i - 1], kind)) return false;
    }
    return true;
  }

  template <class T, class K> bool packed(uint32_t key, const Vec<T> &values, K kind) {
    if (values.empty()) return true;
    const size_t end = m_left;
    for (size_t i = values.len(); i > 0; --i) {
      if (!put(values[i - 1], kind)) return false;
    }
    return varint(end - m_left) && varint(key);
  }

private:
  bool varint(uint64_t value) {
    size_t n = 1;
    for (uint64_t rest = value; rest >= 128; rest >>= 7)
      ++n;
    if (n > m_left) return false;
    m_left -= n;
    if (m_data) {
      uint8_t *p = m_data + m_left;
      while (value >= 128) {
        *p++ = static_cast<uint8_t>(value | 0x80);
        value >>= 7;
      }
      *p = static_cast<uint8_t>(value);
    }
    return true;
  }

  template <class T> bool put(T value, Varint) {
    return varint(static_cast<uint64_t>(value));
  }

  template <class T> bool put(T value, ZigZag) {
    const uint64_t u = static_cast<uint64_t>(value);
    return varint((u << 1) ^ (0 - (u >> 63)));
  }

  template <class T> bool put(T value, Fixed) {
    if (sizeof(T) > m_left) return false;
    m_left -= sizeof(T);
    if (m_data) {
      const auto u = bits(value);
      for (size_t i = 0; i < sizeof(T); ++i)
        m_data[m_left + i] = static_cast<uint8_t>(u >> (8 * i));
    }
    return true;
  }

  bool bytes(Span<const uint8_t> data) {
    if (data.size() > m_left) return false;
    m_left -= data.size();
    if (m_data && !data.empty()) std::memcpy(m_data + m_left, data.data(), data.size());
    return varint(data.size());
  }

  bool put(const Bytes &value, Delimited) {
    return bytes(value.as_span());
  }
  bool put(Span<const uint8_t> value, Delimited) {
    return bytes(value);
  }
  bool put(const String &value, Delimited) {
    return bytes(value.as_bytes());
  }

  template <class T> bool put(const T &value, Delimited) {
    const size_t end = m_left;
    return Codec<T>::write(*this, value) && varint(end - m_left);
  }

  size_t   m_left;
  uint8_t *m_data;
};

class Reader {
public:
  explicit Reader(const Bytes &input) : m_input(input), m_end(input.size()) {}

  Error failure() const {
    if (m_allocation_failed) return Error{ErrorKind::ResourceExhausted, {}};
    return error(ErrorKind::InvalidValue, "invalid protobuf payload");
  }

  template <class T> bool message(T &value) {
    while (m_pos < m_end) {
      uint32_t key;
      if (!tag(key) || !Codec<T>::read(*this, key, value)) return false;
    }
    return true;
  }

  template <class T, class K> bool field(T &value, K kind) {
    return take(value, kind);
  }

  template <class T, class K> bool field(Option<T> &value, K kind) {
    // A second occurrence merges into a singular submessage. Scalars replace
    // the previous value, including explicitly present default values.
    if (value.is_none()) value = Option<T>(T{});
    return take(value.unwrap(), kind);
  }

  template <size_t I, class T, class K> bool oneof(Option<T> &value, K kind) {
    // Select by declaration index, including when two alternatives share a
    // C++ type. Only a repeat of the active submessage merges into it.
    XPP_IF_SOME(active, value) {
      if (active->template is<I>()) return take(active->template get<I>(), kind);
    }
    value = T(InPlaceIndex<I>{});
    return take(value.unwrap().template get<I>(), kind);
  }

  template <class T, class K> bool field(Vec<T> &values, K kind) {
    T item{};
    if (!take(item, kind)) return false;
    return allocated(values.try_push(std::move(item)));
  }

  template <class Entry> bool map(Vec<Entry> &entries) {
    // An unknown field on the entry itself makes the whole entry unknown.
    // A message-valued entry can contain its own independent maps.
    const bool outer = m_unknown_entry;
    m_unknown_entry  = false;
    Entry entry{};
    if (!take(entry, Delimited{})) return false;
    const bool drop = m_unknown_entry;
    m_unknown_entry = outer;
    return drop || allocated(entries.try_push(std::move(entry)));
  }

  bool unknown_entry(uint32_t key) {
    m_unknown_entry = true;
    return skip(key);
  }

  template <class T, class K> bool packed(Vec<T> &values, K kind) {
    size_t end;
    if (!length(end)) return false;
    // Reserve a complete fixed-width segment once. Later segments use Vec's
    // geometric growth so many small occurrences still append in linear time.
    if (std::is_same<K, Fixed>::value) {
      if ((end - m_pos) % sizeof(T)) return false;
      if (values.empty() && !allocated(values.try_reserve((end - m_pos) / sizeof(T)))) return false;
    }
    const size_t outer_end = m_end;
    m_end                  = end;
    while (m_pos < m_end) {
      if (!field(values, kind)) return false;
    }
    m_end = outer_end;
    return true;
  }

  bool skip(uint32_t key, unsigned depth = 0) {
    uint64_t ignored;
    size_t   end;
    switch (key & 7) {
    case 0:
      return varint(ignored);
    case 1:
      return advance(8);
    case 2:
      if (!length(end)) return false;
      m_pos = end;
      return true;
    case 3:
      // Groups can occur in unknown fields. Match the end tag and bound
      // recursion even though generated message types are acyclic.
      if (depth >= 100) return false;
      while (m_pos < m_end) {
        uint32_t nested;
        if (!tag(nested)) return false;
        if ((nested & 7) == 4) return (nested >> 3) == (key >> 3);
        if (!skip(nested, depth + 1)) return false;
      }
      return false;
    case 5:
      return advance(4);
    default:
      return false;
    }
  }

private:
  bool allocated(Result<void, AllocError> result) {
    if (result.is_ok()) return true;
    m_allocation_failed = true;
    return false;
  }

  bool advance(size_t n) {
    if (n > m_end - m_pos) return false;
    m_pos += n;
    return true;
  }

  bool varint(uint64_t &value, unsigned width = 64) {
    value = 0;
    for (unsigned shift = 0; shift < width && m_pos < m_end; shift += 7) {
      const uint8_t byte = m_input[m_pos++];
      if (shift == 63 && byte > 1) return false;
      value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      if (byte < 128) return true;
    }
    return false;
  }

  bool tag(uint32_t &key) {
    uint64_t raw;
    if (!varint(raw, 32) || raw < 8 || raw > UINT32_MAX) return false;
    key = static_cast<uint32_t>(raw);
    return true;
  }

  bool length(size_t &end) {
    uint64_t n;
    if (!varint(n, 32) || n > m_end - m_pos) return false;
    end = m_pos + static_cast<size_t>(n);
    return true;
  }

  template <class T> bool take(T &value, Varint) {
    uint64_t u;
    if (!varint(u)) return false;
    value = static_cast<T>(u);
    return true;
  }

  template <class T> bool take(T &value, ZigZag) {
    uint64_t u;
    if (!varint(u)) return false;
    const auto word = static_cast<Bits<T>>(u);
    value           = static_cast<T>(word >> 1);
    if (word & 1) value = -1 - value;
    return true;
  }

  template <class T> bool take(T &value, Fixed) {
    if (!advance(sizeof(T))) return false;
    Bits<T> u = 0;
    for (size_t i = 0; i < sizeof(T); ++i)
      u |= static_cast<Bits<T>>(m_input[m_pos - sizeof(T) + i]) << (8 * i);
    std::memcpy(&value, &u, sizeof(value));
    return true;
  }

  bool take(Bytes &value, Delimited) {
    size_t end;
    if (!length(end)) return false;
    value = end == m_pos ? Bytes() : m_input.slice(m_pos, end - m_pos);
    m_pos = end;
    return true;
  }

  bool take(String &value, Delimited) {
    size_t end;
    if (!length(end)) return false;
    auto parsed = Str::from_utf8({m_input.data() + m_pos, end - m_pos});
    XPP_IF_OK(text, parsed) {
      value.clear();
      m_pos = end;
      return allocated(value.try_push_str(*text));
    }
    return false;
  }

  template <class T> bool take(T &value, Delimited) {
    size_t end;
    if (!length(end)) return false;
    const size_t outer_end = m_end;
    m_end                  = end;
    if (!message(value)) return false;
    m_end = outer_end;
    return true;
  }

  const Bytes &m_input;
  size_t       m_pos = 0;
  size_t       m_end;
  bool         m_allocation_failed = false;
  bool         m_unknown_entry     = false;
};

// Finish only after all fragments of a singular message have merged. Sorting
// on every occurrence would repeatedly process the growing prefix of a map.
template <class T> struct MapFields {
  static bool finish(T &) {
    return true;
  }
};

template <class T> bool finish_maps(T &value) {
  return MapFields<T>::finish(value);
}

template <class T> bool finish_maps(Option<T> &value) {
  XPP_IF_SOME(item, value) {
    return finish_maps(*item);
  }
  return true;
}

template <size_t I, class T> bool finish_maps(Option<T> &value) {
  XPP_IF_SOME(active, value) {
    if (active->template is<I>()) return finish_maps(active->template get<I>());
  }
  return true;
}

template <class T> bool finish_maps(Vec<T> &values) {
  for (auto &value : values) {
    if (!finish_maps(value)) return false;
  }
  return true;
}

// Sort indices rather than moving whole messages. For equal keys, the last
// wire occurrence sorts first. Compact survivors in their original wire order.
template <class Entry> bool finish_map(Vec<Entry> &entries) {
  const size_t n = entries.len();
  if (n > 1) {
    size_t      small[8];
    Vec<size_t> storage;
    size_t     *order = small;
    if (n > sizeof(small) / sizeof(small[0])) {
      if (storage.try_resize(n, 0).is_err()) return false;
      order = storage.data();
    }
    std::iota(order, order + n, size_t{0});
    auto same_key = [&](size_t a, size_t b) { return entries[a].key == entries[b].key; };
    std::sort(order, order + n, [&](size_t a, size_t b) {
      return same_key(a, b) ? a > b : entries[a].key < entries[b].key;
    });
    auto         end  = std::unique(order, order + n, same_key);
    const size_t kept = static_cast<size_t>(end - order);
    if (kept != n) {
      std::sort(order, end);
      for (size_t i = 0; i < kept; ++i) {
        if (i != order[i]) entries[i] = std::move(entries[order[i]]);
      }
      entries.truncate(kept);
    }
  }
  return finish_maps(entries);
}

} // namespace _

/// Encode into a single owned buffer. The zero-filled prefix is excluded from
/// max_payload. Oversize and overflowing requests fail before allocation.
template <class T>
Result<Vec<uint8_t>, Error> encode(const T &value, size_t prefix = 0,
                                   size_t max_payload = INT32_MAX) {
  const size_t limit = max_payload < INT32_MAX ? max_payload : INT32_MAX;
  _::Writer    count(limit);
  if (!Codec<T>::write(count, value)) return err(Error{ErrorKind::ResourceExhausted, {}});
  const size_t size = limit - count.left();
  if (prefix > static_cast<size_t>(PTRDIFF_MAX) - size)
    return err(Error{ErrorKind::ResourceExhausted, {}});
  Vec<uint8_t> out;
  if (out.try_resize(prefix + size, 0).is_err())
    return err(Error{ErrorKind::ResourceExhausted, {}});
  if (size) {
    _::Writer writer(size, out.data() + prefix);
    if (!Codec<T>::write(writer, value) || writer.left())
      return err(error(ErrorKind::InvalidValue, "inconsistent protobuf size"));
  }
  return ok(std::move(out));
}

/// Decode one complete payload. Nonempty bytes fields retain the input's
/// backing storage. Unknown fields are validated and skipped. Maps retain
/// the last entry for each key, in the wire order of the surviving entries.
template <class T> Result<T, Error> decode(const Bytes &input) {
  if (input.size() > INT32_MAX) return err(Error{ErrorKind::ResourceExhausted, {}});
  T         value{};
  _::Reader reader(input);
  if (!reader.message(value)) return err(reader.failure());
  if (!_::finish_maps(value)) return err(Error{ErrorKind::ResourceExhausted, {}});
  return ok(std::move(value));
}

} // namespace protobuf
} // namespace serde
} // namespace xpp

#endif // XPP_SERDE_PROTOBUF_H
