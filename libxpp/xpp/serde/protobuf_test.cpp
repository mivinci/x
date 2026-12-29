/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/option.h>
#include <xpp/serde/error.h>
#include <xpp/serde/protobuf.h>
#include <xpp/string.h>
#include <xpp/vec.h>

namespace {

using xpp::Bytes;
using xpp::Option;
using xpp::String;
using xpp::Vec;
using xpp::serde::ErrorKind;

namespace pb = xpp::serde::protobuf;

struct Child {
  String name;
  Bytes  data;
};

struct Inconsistent {
  mutable bool first = true;
};

struct Record {
  Option<Child>   item;
  Vec<Child>      history;
  Vec<int32_t>    changes;
  Vec<uint32_t>   sizes;
  Option<int64_t> count;
  double          ratio  = 0;
  int32_t         offset = 0;
};

} // namespace

// Keep the normal CMake test target independent of protoc. These fixtures
// use the same entry points as the generated message specializations.
namespace xpp {
namespace serde {
namespace protobuf {

template <> struct Codec<Inconsistent> {
  static bool write(_::Writer &out, const Inconsistent &value) {
    const bool emit = value.first;
    value.first     = false;
    return out.field(8, emit, _::Varint{});
  }
};

template <> struct Codec<Child> {
  static bool write(_::Writer &out, const Child &value) {
    return out.field(18, value.data, _::Delimited{}) && out.field(10, value.name, _::Delimited{});
  }
  static bool read(_::Reader &in, uint32_t key, Child &value) {
    switch (key) {
    case 10:
      return in.field(value.name, _::Delimited{});
    case 18:
      return in.field(value.data, _::Delimited{});
    default:
      return in.skip(key);
    }
  }
};

template <> struct Codec<Record> {
  static bool write(_::Writer &out, const Record &value) {
    return out.field(56, value.offset, _::Varint{}) && out.field(49, value.ratio, _::Fixed{}) &&
           out.field(40, value.count, _::Varint{}) && out.field(37, value.sizes, _::Fixed{}) &&
           out.packed(26, value.changes, _::ZigZag{}) &&
           out.field(18, value.history, _::Delimited{}) &&
           out.field(10, value.item, _::Delimited{});
  }
  static bool read(_::Reader &in, uint32_t key, Record &value) {
    switch (key) {
    case 10:
      return in.field(value.item, _::Delimited{});
    case 18:
      return in.field(value.history, _::Delimited{});
    case 24:
      return in.field(value.changes, _::ZigZag{});
    case 26:
      return in.packed(value.changes, _::ZigZag{});
    case 34:
      return in.packed(value.sizes, _::Fixed{});
    case 37:
      return in.field(value.sizes, _::Fixed{});
    case 40:
      return in.field(value.count, _::Varint{});
    case 49:
      return in.field(value.ratio, _::Fixed{});
    case 56:
      return in.field(value.offset, _::Varint{});
    default:
      return in.skip(key);
    }
  }
};

} // namespace protobuf
} // namespace serde
} // namespace xpp

namespace {

template <size_t N> Bytes wire(const char (&data)[N]) {
  return Bytes::from(data, N - 1);
}

TEST(Protobuf, PayloadLimitExcludesZeroPrefix) {
  Record value;
  value.item   = Child{};
  value.count  = int64_t{0};
  auto encoded = pb::encode(value, 5, 4);
  ASSERT_TRUE(encoded.is_ok());
  EXPECT_EQ(Bytes::from(std::move(encoded).unwrap()), wire("\0\0\0\0\0\x0a\0\x28\0"));

  auto oversized = pb::encode(value, 5, 3);
  ASSERT_TRUE(oversized.is_err());
  EXPECT_EQ(oversized.unwrap_err().kind, ErrorKind::ResourceExhausted);
  auto overflow = pb::encode(value, SIZE_MAX);
  ASSERT_TRUE(overflow.is_err());
  EXPECT_EQ(overflow.unwrap_err().kind, ErrorKind::ResourceExhausted);
  auto empty = pb::encode(Record{}, 2, 0);
  ASSERT_TRUE(empty.is_ok());
  EXPECT_EQ(Bytes::from(std::move(empty).unwrap()), wire("\0\0"));
}

TEST(Protobuf, InconsistentSecondPassIsInvalid) {
  auto result = pb::encode(Inconsistent{});
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind, ErrorKind::InvalidValue);
}

TEST(Protobuf, RetainsSlicedBytesAndChecksUtf8ByLength) {
  auto input   = wire("\0\0\x0a\x03"
                        "a\0b"
                        "\x12\x02\xff\0");
  auto decoded = pb::decode<Child>(input.slice_from(2));
  ASSERT_TRUE(decoded.is_ok());
  const auto &value = decoded.unwrap();
  EXPECT_EQ(value.data.data(), input.data() + 9);
  input = Bytes();
  EXPECT_EQ(value.data, wire("\xff\0"));
  ASSERT_EQ(value.name.len(), 3u);
  EXPECT_EQ(std::memcmp(value.name.as_bytes().data(), "a\0b", 3), 0);
  EXPECT_TRUE(pb::decode<Child>(wire("\x0a\x02\xc0\x80")).is_err());
}

TEST(Protobuf, MergesSingularMessagesAndAppendsRepeatedMessages) {
  auto decoded = pb::decode<Record>(wire("\x0a\x03\x0a\x01x"
                                         "\x12\0"
                                         "\x0a\x03\x12\x01z"
                                         "\x12\x03\x0a\x01y"
                                         "\x28\x01\x28\0"
                                         "\x0a\x03\x0a\x01w"));
  ASSERT_TRUE(decoded.is_ok());
  const auto &value = decoded.unwrap();
  ASSERT_TRUE(value.item.is_some());
  EXPECT_EQ(value.item.unwrap().name, "w");
  EXPECT_EQ(value.item.unwrap().data, wire("z"));
  ASSERT_TRUE(value.count.is_some());
  EXPECT_EQ(value.count.unwrap(), 0);
  ASSERT_EQ(value.history.len(), 2u);
  EXPECT_TRUE(value.history[0].name.empty());
  EXPECT_EQ(value.history[1].name, "y");
  auto encoded = pb::encode(value);
  ASSERT_TRUE(encoded.is_ok());
  EXPECT_EQ(Bytes::from(std::move(encoded).unwrap()), wire("\x0a\x06\x0a\x01w\x12\x01z"
                                                           "\x12\0"
                                                           "\x12\x03\x0a\x01y"
                                                           "\x28\0"));
}

TEST(Protobuf, MixedPackedAndExpandedSegmentsKeepOrder) {
  auto decoded = pb::decode<Record>(wire("\x1a\x02\x01\x02"
                                         "\x18\0"
                                         "\x1a\0"
                                         "\x1a\x05\xff\xff\xff\xff\x0f"
                                         "\x22\x08\x78\x56\x34\x12\0\0\0\0"
                                         "\x25\x01\0\0\0"));
  ASSERT_TRUE(decoded.is_ok());
  const auto &value = decoded.unwrap();
  ASSERT_EQ(value.changes.len(), 4u);
  EXPECT_EQ(value.changes[0], -1);
  EXPECT_EQ(value.changes[1], 1);
  EXPECT_EQ(value.changes[2], 0);
  EXPECT_EQ(value.changes[3], INT32_MIN);
  ASSERT_EQ(value.sizes.len(), 3u);
  EXPECT_EQ(value.sizes[0], 0x12345678u);
  EXPECT_EQ(value.sizes[1], 0u);
  EXPECT_EQ(value.sizes[2], 1u);
  auto encoded = pb::encode(value);
  ASSERT_TRUE(encoded.is_ok());
  EXPECT_EQ(Bytes::from(std::move(encoded).unwrap()), wire("\x1a\x08\x01\x02\0\xff\xff\xff\xff\x0f"
                                                           "\x25\x78\x56\x34\x12"
                                                           "\x25\0\0\0\0"
                                                           "\x25\x01\0\0\0"));
}

TEST(Protobuf, NegativeZeroAndSignExtendedInt32) {
  Record value;
  value.ratio  = -0.0;
  value.offset = -1;
  auto encoded = pb::encode(value);
  ASSERT_TRUE(encoded.is_ok());
  auto bytes = Bytes::from(std::move(encoded).unwrap());
  EXPECT_EQ(bytes, wire("\x31\0\0\0\0\0\0\0\x80"
                        "\x38\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01"));
  auto decoded = pb::decode<Record>(bytes);
  ASSERT_TRUE(decoded.is_ok());
  EXPECT_EQ(decoded.unwrap().offset, -1);
  EXPECT_EQ(std::memcmp(&decoded.unwrap().ratio, &value.ratio, sizeof(double)), 0);
}

TEST(Protobuf, SkipsUnknownFieldsAndMismatchedWireTypes) {
  auto decoded = pb::decode<Record>(wire("\x08\x01"
                                         "\x41\0\0\0\0\0\0\0\0"
                                         "\x4a\x02\0\0"
                                         "\x53\x5b\x5c\x54"
                                         "\x65\0\0\0\0"
                                         "\x28\x07"));
  ASSERT_TRUE(decoded.is_ok());
  EXPECT_TRUE(decoded.unwrap().item.is_none());
  auto encoded = pb::encode(decoded.unwrap());
  ASSERT_TRUE(encoded.is_ok());
  EXPECT_EQ(Bytes::from(std::move(encoded).unwrap()), wire("\x28\x07"));
}

TEST(Protobuf, BoundsUnknownGroupDepth) {
  for (size_t depth = 100; depth <= 101; ++depth) {
    Vec<uint8_t> input;
    input.resize(depth, 0x53);
    input.resize(depth * 2, 0x54);
    auto decoded = pb::decode<Record>(Bytes::from(std::move(input)));
    EXPECT_EQ(decoded.is_ok(), depth == 100);
  }
}

TEST(Protobuf, RejectsMalformedFieldsAtTheirOwnBoundary) {
  const Bytes invalid[] = {wire("\0"),
                           wire("\x07"),
                           wire("\x0e"),
                           wire("\x0f"),
                           wire("\x80"),
                           wire("\xff\xff\xff\xff\x10"),
                           wire("\xa8\x80\x80\x80\x80\0\0"),
                           wire("\x28\xff\xff\xff\xff\xff\xff\xff\xff\xff\x02"),
                           wire("\x28\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\0"),
                           wire("\x0a\x80\x80\x80\x80\x08"),
                           wire("\x0a\x80\x80\x80\x80\x80\0"),
                           wire("\x0a\x04\x12\x01"),
                           wire("\x0a\x02\x0a\x01\x28\0"),
                           wire("\x1a\x01\x80\x28\0"),
                           wire("\x22\x03\0\0\0\x28\0"),
                           wire("\x41\0"),
                           wire("\x4a\xff\xff\xff\xff\x07"),
                           wire("\x53"),
                           wire("\x53\x5c"),
                           wire("\x54"),
                           wire("\x65\0\0")};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    SCOPED_TRACE(i);
    auto decoded = pb::decode<Record>(invalid[i]);
    ASSERT_TRUE(decoded.is_err());
    EXPECT_EQ(decoded.unwrap_err().kind, ErrorKind::InvalidValue);
  }
}

} // namespace
