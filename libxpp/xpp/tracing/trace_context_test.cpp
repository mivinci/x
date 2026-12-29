/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "trace_context.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>
#include <xpp/string.h>
#include <xpp/tracing/field.h>

namespace {

using xpp::String;
using xpp::tracing::format_traceparent;
using xpp::tracing::parse_traceparent;
using xpp::tracing::Text;
using xpp::tracing::TraceContext;
using xpp::tracing::valid_tracestate;

constexpr char kSampled[]   = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
constexpr char kUnsampled[] = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00";

TEST(Traceparent, ParsesAndFormatsW3cExamples) {
  const char *examples[] = {kUnsampled, kSampled};
  for (size_t i = 0; i < 2; ++i) {
    auto parsed = parse_traceparent(examples[i]);
    ASSERT_TRUE(parsed.is_some());
    const TraceContext &context = parsed.unwrap();
    EXPECT_TRUE(context.valid());
    EXPECT_EQ(context.trace_id_high, UINT64_C(0x4bf92f3577b34da6));
    EXPECT_EQ(context.trace_id_low, UINT64_C(0xa3ce929d0e0e4736));
    EXPECT_EQ(context.span_id, UINT64_C(0x00f067aa0ba902b7));
    EXPECT_EQ(context.flags, i);
    EXPECT_EQ(context.sampled(), i == 1);

    char out[56];
    std::memset(out, '?', sizeof(out));
    ASSERT_TRUE(format_traceparent(context, out));
    ASSERT_EQ(out[55], '\0');
    EXPECT_STREQ(out, examples[i]);
  }
}

TEST(Traceparent, AllowsEitherTraceIdHalfToBeZeroAndPadsToFixedWidth) {
  constexpr TraceContext high(1, 0, 2);
  constexpr TraceContext low(0, UINT64_MAX, UINT64_MAX, 1);
  char                   out[56];
  ASSERT_TRUE(format_traceparent(high, out));
  EXPECT_EQ(Text(out, 55), Text("00-00000000000000010000000000000000-0000000000000002-00"));
  auto parsed = parse_traceparent(Text(out, 55));
  ASSERT_TRUE(parsed.is_some());
  EXPECT_EQ(parsed.unwrap().trace_id_high, 1u);
  EXPECT_EQ(parsed.unwrap().trace_id_low, 0u);

  ASSERT_TRUE(format_traceparent(low, out));
  EXPECT_EQ(Text(out, 55), Text("00-0000000000000000ffffffffffffffff-ffffffffffffffff-01"));
  parsed = parse_traceparent(Text(out, 55));
  ASSERT_TRUE(parsed.is_some());
  EXPECT_EQ(parsed.unwrap().trace_id_high, 0u);
  EXPECT_EQ(parsed.unwrap().trace_id_low, UINT64_MAX);
  EXPECT_EQ(parsed.unwrap().span_id, UINT64_MAX);
}

TEST(Traceparent, RejectsAllZeroTraceOrSpanId) {
  constexpr TraceContext empty;
  EXPECT_FALSE(empty.valid());
  EXPECT_FALSE(empty.sampled());
  char out[56] = "untouched";
  EXPECT_FALSE(format_traceparent(TraceContext(0, 0, 1, 1), out));
  EXPECT_FALSE(format_traceparent(TraceContext(1, 1, 0, 1), out));
  EXPECT_STREQ(out, "untouched");
  EXPECT_TRUE(
    parse_traceparent("00-00000000000000000000000000000000-00f067aa0ba902b7-01").is_none());
  EXPECT_TRUE(
    parse_traceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01").is_none());
}

TEST(Traceparent, ValidatesEveryByteOfTheLengthDelimitedPrefix) {
  EXPECT_TRUE(parse_traceparent(Text()).is_none());
  char data[55];
  std::memcpy(data, kSampled, sizeof(data));
  ASSERT_TRUE(parse_traceparent(Text(data, sizeof(data))).is_some());
  for (size_t i = 0; i < sizeof(data); ++i) {
    EXPECT_TRUE(parse_traceparent(Text(data, i)).is_none()) << i;
    data[i] = 'A';
    EXPECT_TRUE(parse_traceparent(Text(data, sizeof(data))).is_none()) << i;
    data[i] = '\0';
    EXPECT_TRUE(parse_traceparent(Text(data, sizeof(data))).is_none()) << i;
    data[i] = kSampled[i];
  }
}

TEST(Traceparent, RejectsPaddingMalformedFieldsAndMultipleValues) {
  const char *invalid[] = {
    " 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01 ",
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-extra",
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0g",
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01,"
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
    "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
    "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0",
    "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-010",
    "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-extra,"
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
    "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-extra\r\n",
  };
  for (const char *header : invalid)
    EXPECT_TRUE(parse_traceparent(header).is_none()) << header;
}

TEST(Traceparent, ReadsUnknownFlagsButEmitsOnlyTheSampledBit) {
  auto parsed = parse_traceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-fe");
  ASSERT_TRUE(parsed.is_some());
  EXPECT_EQ(parsed.unwrap().flags, 0xfe);
  EXPECT_FALSE(parsed.unwrap().sampled());
  char out[56];
  ASSERT_TRUE(format_traceparent(parsed.unwrap(), out));
  EXPECT_STREQ(out, kUnsampled);

  parsed = parse_traceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-ff");
  ASSERT_TRUE(parsed.is_some());
  EXPECT_EQ(parsed.unwrap().flags, 0xff);
  EXPECT_TRUE(parsed.unwrap().sampled());
  ASSERT_TRUE(format_traceparent(parsed.unwrap(), out));
  EXPECT_STREQ(out, kSampled);
}

TEST(Traceparent, AcceptsFutureVersionsWithOrWithoutOpaqueExtensions) {
  const char *headers[] = {
    "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
    "fe-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-09-Opaque-v2",
  };
  for (const char *header : headers) {
    auto parsed = parse_traceparent(header);
    ASSERT_TRUE(parsed.is_some()) << header;
    char out[56];
    ASSERT_TRUE(format_traceparent(parsed.unwrap(), out));
    EXPECT_STREQ(out, kSampled);
  }
}

TEST(Tracestate, AcceptsCombinedFieldsAndEmptyMembers) {
  EXPECT_TRUE(valid_tracestate("rojo=00f067aa0ba902b7,congo=t61rcWkgMzE"));
  EXPECT_TRUE(valid_tracestate(" \t, a0_-*/= !+ -< >~\t, ,1tenant@system-1=A,"));
  EXPECT_TRUE(valid_tracestate("a=1,aa=2,a@b=3,a@c=4"));
  EXPECT_TRUE(valid_tracestate(""));
  EXPECT_TRUE(valid_tracestate(" \t"));
  EXPECT_FALSE(valid_tracestate(Text()));
}

TEST(Tracestate, RejectsInvalidKeysValuesAndDuplicates) {
  const char *invalid[] = {
    "missing",
    "=value",
    "a=",
    "a= \t",
    "a =v",
    "a=\tv",
    "a=b=c",
    "a=b,c",
    "A=v",
    "aB=v",
    "1=v",
    "_a=v",
    "a.b=v",
    "@sys=v",
    "a@=v",
    "a@1=v",
    "a@b@c=v",
    "-a@b=v",
    "a@B=v",
    "a=b\tc",
    "a=b\n",
    "a=b\r",
    "a=\x7f",
    "a=\x80",
    "a=b, c=x, a=d",
    "1@sys=x,, 1@sys=y",
  };
  for (const char *value : invalid)
    EXPECT_FALSE(valid_tracestate(value)) << value;
  EXPECT_FALSE(valid_tracestate(Text("a=x\0y", 5)));
}

TEST(Tracestate, EnforcesSimpleAndMultiTenantKeyAndValueLengths) {
  const String a      = String::from_utf8_lossy("a");
  auto         member = [&a](size_t key, size_t system, size_t value) -> String {
    String state = a.repeat(key);
    if (system) {
      state.push('@');
      state.push_str(a.repeat(system));
    }
    state.push('=');
    state.push_str(a.repeat(value));
    return state;
  };
  EXPECT_TRUE(valid_tracestate(member(256, 0, 1)));
  EXPECT_FALSE(valid_tracestate(member(257, 0, 1)));
  EXPECT_TRUE(valid_tracestate(member(241, 14, 1)));
  EXPECT_FALSE(valid_tracestate(member(242, 1, 1)));
  EXPECT_FALSE(valid_tracestate(member(1, 15, 1)));
  EXPECT_TRUE(valid_tracestate(member(1, 0, 256)));
  EXPECT_FALSE(valid_tracestate(member(1, 0, 257)));
}

TEST(Tracestate, CountsEmptyMembersAndWhitespaceAgainstCombinedLimits) {
  String members;
  members.push_str("a=0,b=0,c=0,d=0,e=0,f=0,g=0,h=0,i=0,j=0,k=0,l=0,m=0,n=0,o=0,p=0,"
                   "q=0,r=0,s=0,t=0,u=0,v=0,w=0,x=0,y=0,z=0,aa=0,ab=0,ac=0,ad=0,ae=0,af=0");
  EXPECT_TRUE(valid_tracestate(members));
  members.push(',');
  EXPECT_FALSE(valid_tracestate(members));
  members.push_str("ag=0");
  EXPECT_FALSE(valid_tracestate(members));

  const String x = String::from_utf8_lossy("x");
  String       state;
  state.push_str("a=");
  state.push_str(x.repeat(256));
  state.push_str(", b=");
  state.push_str(x.repeat(250));
  ASSERT_EQ(state.len(), 512u);
  EXPECT_TRUE(valid_tracestate(state));
  state.push(' ');
  EXPECT_FALSE(valid_tracestate(state));
}

} // namespace
