/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "webtransport_settings_private.h"
#include "webtransport_wire_private.h"

#ifdef X_HAS_WEBTRANSPORT

#include <cstring>
#include <initializer_list>

#include <gtest/gtest.h>

namespace {

TEST(WebTransportWire, VarintsAtEverySplit) {
  // RFC 9000 Appendix A.1 examples, width transitions and browser setting identifiers.
  const struct {
    uint64_t value;
    size_t   len;
    uint8_t  bytes[8];
  } cases[] = {
    {0, 1, {0}},
    {37, 1, {0x25}},
    {X_WT_SETTINGS_H3_DATAGRAM, 1, {0x33}},
    {63, 1, {0x3f}},
    {64, 2, {0x40, 0x40}},
    {15293, 2, {0x7b, 0xbd}},
    {16383, 2, {0x7f, 0xff}},
    {16384, 4, {0x80, 0, 0x40, 0}},
    {494878333, 4, {0x9d, 0x7f, 0x3e, 0x7d}},
    {X_WT_SETTINGS_ENABLE_WEBTRANSPORT, 4, {0xab, 0x60, 0x37, 0x42}},
    {0x3fffffff, 4, {0xbf, 0xff, 0xff, 0xff}},
    {0x40000000, 8, {0xc0, 0, 0, 0, 0x40, 0, 0, 0}},
    {151288809941952652, 8, {0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c}},
    {0x3fffffffffffffff, 8, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}},
  };
  uint8_t  wire[8];
  uint64_t value = 0;
  for (const auto &v : cases) {
    ASSERT_EQ(v.len, xWtVarintWrite(wire, v.value));
    EXPECT_EQ(0, std::memcmp(wire, v.bytes, v.len));
    value = UINT64_MAX;
    for (size_t i = 0; i < v.len; ++i)
      EXPECT_EQ(0u, xWtVarintRead(v.bytes, i, &value));
    EXPECT_EQ(UINT64_MAX, value);
    ASSERT_EQ(v.len, xWtVarintRead(v.bytes, sizeof(v.bytes), &value));
    EXPECT_EQ(v.value, value);
  }
  EXPECT_EQ(0u, xWtVarintWrite(wire, UINT64_C(1) << 62));
  const uint8_t padded[] = {0x40, 0x25};
  ASSERT_EQ(2u, xWtVarintRead(padded, sizeof(padded), &value));
  EXPECT_EQ(37u, value);
}

TEST(WebTransportWire, StreamsCarryFullConnectIdAndLeavePayload) {
  uint8_t wire[X_WT_MAX_STREAM_PREFIX];
  for (bool uni : {false, true}) {
    const uint8_t type   = uni ? 0x54 : 0x41;
    const uint8_t data[] = {0x40, type, 0x41, 0x04, 0xfe};
    uint64_t      id     = 1;
    ASSERT_EQ(4u, xWtStreamWrite(wire, uni, 260));
    EXPECT_EQ(0, std::memcmp(data, wire, 4));
    EXPECT_EQ(X_WT_OTHER, xWtStreamRead(data, sizeof(data), !uni, &id));
    EXPECT_EQ(1u, id);
    EXPECT_EQ(4, xWtStreamRead(data, sizeof(data), uni, &id));
    EXPECT_EQ(260u, id);

    const uint8_t padded[] = {0xc0, 0,    0,    0,    0,    0,    0,    type,
                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfc};
    for (size_t i = 0; i < sizeof(padded); ++i)
      EXPECT_EQ(X_WT_MORE, xWtStreamRead(padded, i, uni, &id));
    EXPECT_EQ(260u, id);
    EXPECT_EQ(16, xWtStreamRead(padded, sizeof(padded), uni, &id));
    EXPECT_EQ(0x3ffffffffffffffcu, id);
  }
}

TEST(WebTransportWire, ProbePreservesHttpAndQpackPrefixes) {
  const uint8_t types[] = {0, 1, 2, 3};
  uint64_t      id      = 99;
  for (uint8_t type : types) {
    const uint8_t data[] = {type, 0x40, 0x54, 0};
    EXPECT_EQ(X_WT_OTHER, xWtStreamRead(data, 1, true, &id));
    EXPECT_EQ(X_WT_OTHER, xWtStreamRead(data, sizeof(data), true, &id));
    EXPECT_EQ(X_WT_OTHER, xWtStreamRead(data, sizeof(data), false, &id));
  }
  const uint8_t extended[] = {0x40, 0x01};
  EXPECT_EQ(X_WT_MORE, xWtStreamRead(extended, 1, false, &id));
  EXPECT_EQ(X_WT_OTHER, xWtStreamRead(extended, 2, false, &id));
  EXPECT_EQ(99u, id);
}

TEST(WebTransportWire, DatagramQuarterIdAndSessionLimits) {
  uint8_t       wire[10];
  uint64_t      id     = 0;
  const uint8_t data[] = {0x40, 0x41, 0xfe};
  ASSERT_EQ(2u, xWtDatagramWrite(wire, 260));
  EXPECT_EQ(0, std::memcmp(data, wire, 2));
  EXPECT_EQ(2, xWtDatagramRead(data, sizeof(data), &id));
  EXPECT_EQ(260u, id);
  EXPECT_EQ(X_WT_INVALID, xWtDatagramRead(nullptr, 0, &id));
  EXPECT_EQ(X_WT_INVALID, xWtDatagramRead(data, 1, &id));
  const uint8_t too_large[] = {0xd0, 0, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(X_WT_INVALID, xWtDatagramRead(too_large, sizeof(too_large), &id));
  const uint8_t invalid_ids[] = {1, 2, 3};
  for (uint8_t low : invalid_ids) {
    const uint8_t invalid[] = {0x40, 0x54, low};
    EXPECT_EQ(X_WT_INVALID, xWtStreamRead(invalid, sizeof(invalid), true, &id));
    EXPECT_EQ(0u, xWtDatagramWrite(wire, low));
    EXPECT_EQ(0u, xWtStreamWrite(wire, false, low));
  }
  EXPECT_EQ(260u, id);
  EXPECT_EQ(0u, xWtStreamWrite(wire, true, UINT64_C(1) << 62));
  EXPECT_EQ(0u, xWtDatagramWrite(wire, UINT64_C(1) << 62));
  ASSERT_EQ(8u, xWtDatagramWrite(wire, 0x3ffffffffffffffcu));
  ASSERT_EQ(8, xWtDatagramRead(wire, 8, &id));
  EXPECT_EQ(0x3ffffffffffffffcu, id);
  ASSERT_EQ(1u, xWtDatagramWrite(wire, 0));
  ASSERT_EQ(1, xWtDatagramRead(wire, 1, &id));
  EXPECT_EQ(0u, id);
}

TEST(WebTransportWire, StreamErrorsSkipReservedHttpCodes) {
  const uint64_t first = 0x52e4a40fa8db;
  const uint64_t last  = 0x52e5ac983162;
  EXPECT_EQ(first, xWtErrorEncode(0));
  EXPECT_EQ(first + 29, xWtErrorEncode(29));
  EXPECT_EQ(first + 31, xWtErrorEncode(30));
  EXPECT_EQ(0x52e4a40fa9e2u, xWtErrorEncode(255));
  EXPECT_EQ(last, xWtErrorEncode(UINT32_MAX));
  uint32_t code = 17;
  for (uint64_t wire : {first - 1, first + 30, first + 61, last + 1}) {
    EXPECT_FALSE(xWtErrorDecode(wire, &code));
    EXPECT_EQ(17u, code);
  }
  for (uint32_t value : {0u, 29u, 30u, 59u, 60u, 255u, 256u, UINT32_MAX}) {
    ASSERT_TRUE(xWtErrorDecode(xWtErrorEncode(value), &code));
    EXPECT_EQ(value, code);
  }
}

TEST(WebTransportWire, FragmentedUnknownDrainAndClose) {
  // An unknown empty capsule, then a padded type and length hiding a CLOSE prefix.
  const uint8_t data[] = {7, 0,    0xc0, 0,    0,    0, 0,    0,    0,    1,    0x40,
                          3, 0x68, 0x43, 0,    0x80, 0, 0x78, 0xae, 0,    0x68, 0x43,
                          9, 0x89, 0xab, 0xcd, 0xef, 0, 0xf0, 0x90, 0x80, 0x80};
  for (size_t chunk = 1; chunk <= sizeof(data); ++chunk) {
    xWtCapsuleParser p      = {};
    size_t           pos    = 0;
    int              drains = 0;
    int              event  = 0;
    ASSERT_TRUE(xWtCapsuleFinish(&p));
    while (pos < sizeof(data)) {
      size_t len = sizeof(data) - pos;
      if (len > chunk) len = chunk;
      size_t used = 0;
      event       = xWtCapsuleRead(&p, data + pos, len, &used);
      ASSERT_GT(used, 0u);
      ASSERT_LE(used, len);
      pos += used;
      if (event == X_WT_DRAIN) {
        ++drains;
        EXPECT_EQ(20u, pos);
      } else if (pos < sizeof(data)) {
        ASSERT_EQ(X_WT_MORE, event);
        EXPECT_EQ(len, used);
      }
      EXPECT_EQ(pos == 2 || pos == 15 || pos == 20 || pos == sizeof(data), xWtCapsuleFinish(&p));
    }
    EXPECT_EQ(1, drains);
    ASSERT_EQ(X_WT_CLOSE, event);
    EXPECT_EQ(0x89abcdefu, p.code);
    ASSERT_EQ(5u, p.reason_len);
    EXPECT_EQ(0, std::memcmp(p.reason, data + 27, 5));
  }
}

TEST(WebTransportWire, HugeUnknownLengthSkipsBytesAndRejectsTruncatedFin) {
  const uint8_t    header[]      = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  const uint8_t    payload[4096] = {0x80, 0, 0x78, 0xae, 0};
  xWtCapsuleParser p             = {};
  size_t           used;
  ASSERT_EQ(X_WT_MORE, xWtCapsuleRead(&p, header, sizeof(header), &used));
  EXPECT_EQ(sizeof(header), used);
  ASSERT_EQ(X_WT_MORE, xWtCapsuleRead(&p, payload, sizeof(payload), &used));
  EXPECT_EQ(sizeof(payload), used);
  EXPECT_FALSE(xWtCapsuleFinish(&p));
}

TEST(WebTransportWire, CapsuleLengthsAndTerminalClose) {
  const uint8_t bad[][5] = {{0x68, 0x43, 3}, {0x68, 0x43, 0x44, 5}, {0x80, 0, 0x78, 0xae, 1}};
  size_t        used;
  for (const auto &data : bad) {
    xWtCapsuleParser p = {};
    EXPECT_EQ(X_WT_INVALID, xWtCapsuleRead(&p, data, sizeof(data), &used));
    EXPECT_FALSE(xWtCapsuleFinish(&p));
  }
  const uint8_t    data[] = {0x68, 0x43, 4, 0, 0, 0, 0, 0xff};
  xWtCapsuleParser p      = {};
  EXPECT_EQ(X_WT_INVALID, xWtCapsuleRead(&p, data, sizeof(data), &used));
  p = {};
  ASSERT_EQ(X_WT_CLOSE, xWtCapsuleRead(&p, data, 7, &used));
  EXPECT_EQ(0u, p.code);
  EXPECT_EQ(0u, p.reason_len);
  EXPECT_TRUE(xWtCapsuleFinish(&p));
  EXPECT_EQ(X_WT_INVALID, xWtCapsuleRead(&p, data + 7, 1, &used));
  EXPECT_EQ(0u, used);
  EXPECT_FALSE(xWtCapsuleFinish(&p));
}

TEST(WebTransportWire, BoundedCapsuleWritersAndMaximumReason) {
  uint8_t       wire[X_WT_MAX_CLOSE];
  const uint8_t drain[] = {0x80, 0, 0x78, 0xae, 0};
  EXPECT_EQ(0u, xWtDrainWrite(wire, 4));
  ASSERT_EQ(5u, xWtDrainWrite(wire, 5));
  EXPECT_EQ(0, std::memcmp(wire, drain, 5));
  const uint8_t close[] = {0x68, 0x43, 4, 1, 2, 3, 4};
  ASSERT_EQ(7u, xWtCloseWrite(wire, 7, 0x01020304, nullptr, 0));
  EXPECT_EQ(0, std::memcmp(wire, close, 7));
  EXPECT_EQ(0u, xWtCloseWrite(wire, sizeof(wire), 0, nullptr, 1));
  char reason[1025] = "\xc2\x80\xe0\xa0\x80\xed\x9f\xbf\xf4\x8f\xbf\xbf";
  EXPECT_EQ(0u, xWtCloseWrite(wire, sizeof(wire), 0, reason, 1025));
  for (size_t len : {59u, 60u, 1024u}) {
    size_t n = len + (len == 59 ? 7 : 8);
    EXPECT_EQ(0u, xWtCloseWrite(wire, n - 1, 0, reason, len));
    ASSERT_EQ(n, xWtCloseWrite(wire, n, UINT32_MAX, reason, len));
    xWtCapsuleParser p = {};
    size_t           used;
    ASSERT_EQ(X_WT_CLOSE, xWtCapsuleRead(&p, wire, n, &used));
    EXPECT_EQ(n, used);
    EXPECT_EQ(UINT32_MAX, p.code);
    ASSERT_EQ(len, p.reason_len);
    EXPECT_EQ(0, std::memcmp(reason, p.reason, len));
  }
}

TEST(WebTransportWire, InvalidUtf8OnSendAndReceive) {
  for (const char *reason : {"\x80", "\xc0\x80", "\xe0\x9f\xbf", "\xed\xa0\x80", "\xf0\x8f\xbf\xbf",
                             "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xe2\x82", "\xc2!"}) {
    size_t  len      = std::strlen(reason);
    uint8_t wire[11] = {0x68, 0x43, static_cast<uint8_t>(4 + len)};
    EXPECT_EQ(0u, xWtCloseWrite(wire, sizeof(wire), 0, reason, len));
    std::memcpy(wire + 7, reason, len);
    xWtCapsuleParser p = {};
    size_t           used;
    EXPECT_EQ(X_WT_INVALID, xWtCapsuleRead(&p, wire, 7 + len, &used));
    EXPECT_FALSE(xWtCapsuleFinish(&p));
  }
}

TEST(WebTransportWire, SettingsAtEverySplitAndByteByByte) {
  const uint8_t data[] = {
    0x40, 4,    0x80, 0,    0,    27,                     // Non-minimal frame header.
    0x21, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // GREASE.
    0x40, 8,    0x40, 1,    0x33, 1,                      // Extended CONNECT and H3_DATAGRAM.
    0xc0, 0,    0,    0,    0x2b, 0x60, 0x37, 0x42, 0x80, 0, 0, 1, // Padded boolean.
    4,    2,    8,    2, // Invalid as SETTINGS, outside the observed frame.
  };
  const size_t end = sizeof(data) - 4;
  for (size_t i = 0; i <= end; ++i) {
    xWtSettings s = {};
    EXPECT_EQ(i == end ? 1 : 0, xWtSettingsRead(&s, data, i));
    EXPECT_EQ(i == end, s.done);
    ASSERT_EQ(1, xWtSettingsRead(&s, data + i, sizeof(data) - i));
    EXPECT_TRUE(s.done && s.connect && s.datagram && s.webtransport);
    EXPECT_EQ(1, xWtSettingsRead(&s, data + end, 4));
  }
  xWtSettings s = {};
  for (size_t i = 0; i < sizeof(data); ++i)
    ASSERT_EQ(i + 1 >= end ? 1 : 0, xWtSettingsRead(&s, data + i, 1));
  EXPECT_TRUE(s.done && s.connect && s.datagram && s.webtransport);
}

TEST(WebTransportWire, SettingsZeroValuesMissingKeysAndPayloadLimit) {
  const uint8_t zeros[] = {4, 9, 8, 0, 0x33, 0, 0xab, 0x60, 0x37, 0x42, 0};
  const uint8_t empty[] = {4, 0};
  xWtSettings   s       = {};
  EXPECT_EQ(0, xWtSettingsRead(&s, nullptr, 0));
  ASSERT_EQ(1, xWtSettingsRead(&s, zeros, sizeof(zeros)));
  EXPECT_TRUE(s.done);
  EXPECT_FALSE(s.connect || s.datagram || s.webtransport);
  s = {};
  ASSERT_EQ(1, xWtSettingsRead(&s, empty, sizeof(empty)));
  EXPECT_TRUE(s.done);
  EXPECT_FALSE(s.connect || s.datagram || s.webtransport);
  uint8_t full[3 + 512] = {4, 0x42, 0, 0x33, 1, 0x21, 0};
  for (size_t i = 7; i < sizeof(full); i += 4) {
    full[i]     = 0x41;
    full[i + 1] = static_cast<uint8_t>(i / 4);
    full[i + 2] = 0x40;
  }
  s = {};
  EXPECT_EQ(0, xWtSettingsRead(&s, full, sizeof(full) - 1));
  EXPECT_FALSE(s.done || s.datagram);
  ASSERT_EQ(1, xWtSettingsRead(&s, full + sizeof(full) - 1, 1));
  EXPECT_TRUE(s.datagram);
  EXPECT_FALSE(s.connect || s.webtransport);
}

TEST(WebTransportWire, InvalidSettingsStayInvalidAndAppendIsAtomic) {
  const std::initializer_list<uint8_t> frames[] = {
    {1, 0},
    {4, 0x42, 1},
    {4, 1, 8},
    {4, 1, 0xc0},
    {4, 2, 8, 0x40, 1},
    {4, 2, 8, 2},
    {4, 2, 0x33, 2},
    {4, 5, 0xab, 0x60, 0x37, 0x42, 2},
    {4, 5, 8, 0, 0x40, 8, 1},
    {4, 4, 0x33, 1, 0x33, 1},
    {4, 10, 0xab, 0x60, 0x37, 0x42, 0, 0xab, 0x60, 0x37, 0x42, 1},
  };
  for (const auto &frame : frames) {
    xWtSettings s = {};
    ASSERT_EQ(-1, xWtSettingsRead(&s, frame.begin(), frame.size()));
    EXPECT_FALSE(s.done || s.connect || s.datagram || s.webtransport);
    EXPECT_EQ(-1, xWtSettingsRead(&s, nullptr, 0));
    uint8_t control[32] = {};
    std::memcpy(control + 1, frame.begin(), frame.size());
    EXPECT_EQ(0u, xWtSettingsAppend(control, frame.size() + 1, sizeof(control)));
    EXPECT_EQ(0, std::memcmp(control + 1, frame.begin(), frame.size()));
  }
}

TEST(WebTransportWire, AppendPreservesPayloadAndSuffixAcrossLengthBoundary) {
  const uint8_t extra[]  = {0xab, 0x60, 0x37, 0x42, 1};
  const uint8_t suffix[] = {7, 1, 0};
  for (size_t len : {58u, 59u, 63u, 64u}) {
    uint8_t wire[96] = {0, 4};
    size_t  pos      = 2;
    if (len >= 64) wire[pos++] = 0x40;
    wire[pos++]    = static_cast<uint8_t>(len);
    size_t payload = pos;
    for (size_t i = 0; i < len / 2; ++i) {
      wire[pos++] = static_cast<uint8_t>(0x10 + i);
      if (!i && len % 2) wire[pos++] = 0x40;
      wire[pos++] = 1;
    }
    std::memcpy(wire + pos, suffix, sizeof(suffix));
    pos += sizeof(suffix);
    uint8_t before[sizeof(wire)];
    std::memcpy(before, wire, sizeof(wire));
    size_t body  = len + 5 >= 64 ? 4 : 3;
    size_t total = body + len + sizeof(extra) + sizeof(suffix);
    EXPECT_EQ(0u, xWtSettingsAppend(wire, pos, total - 1));
    EXPECT_EQ(0, std::memcmp(wire, before, sizeof(wire)));
    ASSERT_EQ(total, xWtSettingsAppend(wire, pos, total));
    if (body == 4) EXPECT_EQ(0x40, wire[2]);
    EXPECT_EQ(len + 5, wire[body - 1]);
    EXPECT_EQ(0, std::memcmp(wire + body, before + payload, len));
    EXPECT_EQ(0, std::memcmp(wire + body + len, extra, sizeof(extra)));
    EXPECT_EQ(0, std::memcmp(wire + total - sizeof(suffix), suffix, sizeof(suffix)));
    xWtSettings s = {};
    ASSERT_EQ(1, xWtSettingsRead(&s, wire + 1, total - 1));
    EXPECT_TRUE(s.webtransport);
    EXPECT_EQ(0u, xWtSettingsAppend(wire, total, sizeof(wire)));
  }
}

TEST(WebTransportWire, AppendValidatesControlAndPreservesPaddedLength) {
  uint8_t wire[32] = {0, 4, 2, 0x33, 1};
  for (size_t i = 0; i < 5; ++i)
    EXPECT_EQ(0u, xWtSettingsAppend(wire, i, sizeof(wire)));
  EXPECT_EQ(0u, xWtSettingsAppend(wire, 5, 4));
  wire[0] = 2;
  EXPECT_EQ(0u, xWtSettingsAppend(wire, 5, sizeof(wire)));
  uint8_t existing[16] = {0, 4, 5, 0xab, 0x60, 0x37, 0x42, 0};
  EXPECT_EQ(0u, xWtSettingsAppend(existing, 8, sizeof(existing)));
  uint8_t empty[8] = {0, 4, 0};
  ASSERT_EQ(8u, xWtSettingsAppend(empty, 3, sizeof(empty)));
  const uint8_t appended[] = {0, 4, 5, 0xab, 0x60, 0x37, 0x42, 1};
  EXPECT_EQ(0, std::memcmp(empty, appended, sizeof(appended)));
  uint8_t       padded[22] = {0x40, 0, 0x40, 4, 0xc0, 0, 0, 0, 0, 0, 0, 2, 8, 1, 7, 1, 0};
  const uint8_t expected[] = {0x40, 0, 0x40, 4,    0xc0, 0,    0,    0, 0, 0, 0,
                              7,    8, 1,    0xab, 0x60, 0x37, 0x42, 1, 7, 1, 0};
  ASSERT_EQ(sizeof(expected), xWtSettingsAppend(padded, 17, sizeof(padded)));
  EXPECT_EQ(0, std::memcmp(padded, expected, sizeof(expected)));
}

} // namespace

#endif // X_HAS_WEBTRANSPORT
