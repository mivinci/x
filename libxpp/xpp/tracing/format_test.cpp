#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <locale>
#include <string>

#include <gtest/gtest.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/trace_context.h>

namespace {

using xpp::Span;
using xpp::String;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::format_json;
using xpp::tracing::format_text;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::SpanRole;
using xpp::tracing::Text;
using xpp::tracing::TraceContext;
using xpp::tracing::Value;

std::string to_std(const String &text) {
  return std::string(reinterpret_cast<const char *>(text.as_bytes().data()),
                     text.as_bytes().size());
}

TEST(TracingFormatJson, MinimalRecordHasNoTrailingNewline) {
  const Event       event(Metadata(Level::Info), "hello", Fields(), 0);
  const String      json   = format_json(event, Context());
  const std::string actual = to_std(json);
  EXPECT_EQ(actual, "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"hello\",\"fields\":{}}");
  ASSERT_FALSE(actual.empty());
  EXPECT_NE(actual.back(), '\n');
  EXPECT_EQ(actual.find('\n'), std::string::npos);
}

TEST(TracingFormatJson, OptionalMetadataAndIds) {
  const Field   fields[] = {{"n", 42}, {"s", "ok"}, {"b", true}, {"z", nullptr}};
  const Event   event(Metadata(Level::Warn, "svc", "file.cc", 17), "msg", Fields(fields),
                      1234567890123ull);
  const Context context(0xabc, 0xdef, 1);
  EXPECT_EQ(to_std(format_json(event, context)),
            "{\"timestamp_ns\":1234567890123,\"level\":\"WARN\",\"message\":\"msg\","
            "\"target\":\"svc\",\"file\":\"file.cc\",\"line\":17,"
            "\"trace_id\":\"0xabc\",\"span_id\":\"0xdef\",\"parent_id\":\"0x1\","
            "\"fields\":{\"n\":42,\"s\":\"ok\",\"b\":true,\"z\":null}}");
}

TEST(TracingFormatJson, OmittedEmptyAndZeroOptions) {
  const Event   event(Metadata(Level::Error, Text(), "a.cc", 0), Text(), Fields(), 7);
  const Context context(0, 0, 0);
  EXPECT_EQ(to_std(format_json(event, context)),
            "{\"timestamp_ns\":7,\"level\":\"ERROR\",\"message\":\"\","
            "\"file\":\"a.cc\",\"fields\":{}}");
}

#if X_TRACING
TEST(TracingFormat, DistributedIdsArePaddedOnlyForTheCurrentRecord) {
  const Field        fields[] = {{"count", 42}};
  const Event        event(Metadata(Level::Info), "request", Fields(fields), 7);
  const TraceContext wire(0xabc, UINT64_C(0xdef0123456789), 0xbeef, 1);
  const Context      distributed(0x17, wire, 0xcafe, true, SpanRole::HttpServer);
  const Context      local(0x17, 0xbeef, 0xcafe);

  const std::string json       = to_std(format_json(event, distributed));
  const std::string text       = to_std(format_text(event, distributed)) + " ";
  const std::string local_json = to_std(format_json(event, local));
  const std::string local_text = to_std(format_text(event, local)) + " ";
  const std::string empty_json = to_std(format_json(event, Context()));
  const std::string empty_text = to_std(format_text(event, Context())) + " ";

  const auto expect_id = [&](const std::string &key, const char *padded, const char *compact) {
    const std::string json_key = "\"" + key + "\":";
    const std::string text_key = " " + key + "=";
    EXPECT_NE(json.find(json_key + "\"" + padded + "\""), std::string::npos) << json;
    EXPECT_NE(text.find(text_key + padded + " "), std::string::npos) << text;
    EXPECT_NE(local_json.find(json_key + "\"" + compact + "\""), std::string::npos) << local_json;
    EXPECT_NE(local_text.find(text_key + compact + " "), std::string::npos) << local_text;
    EXPECT_EQ(empty_json.find(json_key), std::string::npos) << empty_json;
    EXPECT_EQ(empty_text.find(text_key), std::string::npos) << empty_text;
  };
  expect_id("trace_id", "0000000000000abc000def0123456789", "0x17");
  expect_id("span_id", "000000000000beef", "0xbeef");
  expect_id("parent_id", "000000000000cafe", "0xcafe");
  EXPECT_NE(json.find("\"count\":42"), std::string::npos);
  EXPECT_NE(text.find(" count=42 "), std::string::npos);
  EXPECT_NE(local_json.find("\"count\":42"), std::string::npos);
  EXPECT_NE(local_text.find(" count=42 "), std::string::npos);
  EXPECT_NE(empty_json.find("\"count\":42"), std::string::npos);
  EXPECT_NE(empty_text.find(" count=42 "), std::string::npos);
}
#endif

TEST(TracingFormatJson, ScalarKindsAndIntegerExtremes) {
  const Field fields[] = {
    {"null", nullptr},
    {"bool_false", false},
    {"bool_true", true},
    {"i64_min", std::numeric_limits<int64_t>::min()},
    {"i64_max", std::numeric_limits<int64_t>::max()},
    {"u64_max", std::numeric_limits<uint64_t>::max()},
  };
  const Event       event(Metadata(Level::Trace), "", Fields(fields),
                          std::numeric_limits<uint64_t>::max());
  const std::string json = to_std(format_json(event, Context()));
  EXPECT_NE(json.find("\"timestamp_ns\":18446744073709551615"), std::string::npos);
  EXPECT_NE(json.find("\"null\":null"), std::string::npos);
  EXPECT_NE(json.find("\"bool_false\":false"), std::string::npos);
  EXPECT_NE(json.find("\"bool_true\":true"), std::string::npos);
  EXPECT_NE(json.find("\"i64_min\":-9223372036854775808"), std::string::npos);
  EXPECT_NE(json.find("\"i64_max\":9223372036854775807"), std::string::npos);
  EXPECT_NE(json.find("\"u64_max\":18446744073709551615"), std::string::npos);
}

TEST(TracingFormatJson, FiniteFloatTypeAndRoundtrip) {
  const double values[] = {
    0.0,
    -0.0,
    1.0,
    -1.0,
    1e20,
    1e21,
    1e-6,
    1e-7,
    0.1 + 0.2,
    123456789.123456789,
    std::numeric_limits<double>::max(),
    std::numeric_limits<double>::denorm_min(),
    std::numeric_limits<double>::lowest(),
    -2.5e-300,
  };
  for (double value : values) {
    const Field       fs[] = {{"v", value}};
    const Event       event(Metadata(Level::Info), "m", Fields(fs), 0);
    const std::string json   = to_std(format_json(event, Context()));
    const std::string prefix = "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"m\","
                               "\"fields\":{\"v\":";
    ASSERT_EQ(json.compare(0, prefix.size(), prefix), 0) << json;
    const std::string number = json.substr(prefix.size(), json.size() - prefix.size() - 2);
    ASSERT_FALSE(number.empty()) << json;
    if (value == 0.0 || (std::fabs(value) >= 1.0 && std::fabs(value) < 1e16)) {
      EXPECT_NE(number.find('.'), std::string::npos) << number;
    }
    EXPECT_EQ(number.find(','), std::string::npos) << number;
    EXPECT_EQ(number.find(' '), std::string::npos) << number;
    char        *end    = nullptr;
    const double parsed = std::strtod(number.c_str(), &end);
    ASSERT_TRUE(end && *end == '\0') << number;
    if (value == 0.0) {
      EXPECT_EQ(std::signbit(parsed), std::signbit(value)) << number;
    } else {
      EXPECT_EQ(parsed, value) << number;
    }
  }
}

TEST(TracingFormatJson, NonFiniteFloatsBecomeNull) {
  const double values[] = {
    std::numeric_limits<double>::quiet_NaN(),
    std::numeric_limits<double>::infinity(),
    -std::numeric_limits<double>::infinity(),
  };
  for (double value : values) {
    const Field fs[] = {{"v", value}};
    const Event event(Metadata(Level::Info), "", Fields(fs), 0);
    EXPECT_EQ(to_std(format_json(event, Context())),
              "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"\","
              "\"fields\":{\"v\":null}}");
  }
}

TEST(TracingFormatJson, LocaleIndependent) {
  const Field       fs[] = {{"f", 1.25}, {"g", 0.5}};
  const Event       event(Metadata(Level::Info), "m", Fields(fs), 0);
  const std::string baseline_json = to_std(format_json(event, Context()));
  const std::string baseline_text = to_std(format_text(event, Context()));
  ASSERT_NE(baseline_json.find("1.25"), std::string::npos);

  const char       *saved      = std::setlocale(LC_ALL, nullptr);
  const std::string saved_copy = saved ? saved : "C";
  const char       *changed    = std::setlocale(LC_NUMERIC, "de_DE.UTF-8");
  if (changed) {
    EXPECT_EQ(to_std(format_json(event, Context())), baseline_json);
    EXPECT_EQ(to_std(format_text(event, Context())), baseline_text);
  }
  std::setlocale(LC_ALL, saved_copy.c_str());
}

TEST(TracingFormatJson, CxxGlobalLocaleIndependent) {
  const Field       fs[] = {{"f", 1.25}, {"g", 0.5}};
  const Event       event(Metadata(Level::Info), "m", Fields(fs), 0);
  const std::string baseline_json = to_std(format_json(event, Context()));
  const std::string baseline_text = to_std(format_text(event, Context()));

  const std::locale saved = std::locale::global(std::locale::classic());
  try {
    const std::locale changed("de_DE.UTF-8");
    std::locale::global(changed);
    EXPECT_EQ(to_std(format_json(event, Context())), baseline_json);
    EXPECT_EQ(to_std(format_text(event, Context())), baseline_text);
  } catch (const std::runtime_error &) {}
  std::locale::global(saved);
}

TEST(TracingFormatJson, MultibyteDecimalPointIsNormalized) {
  const Field       fs[] = {{"f", 1.25}, {"g", 0.5}};
  const Event       event(Metadata(Level::Info), "m", Fields(fs), 0);
  const std::string baseline_json = to_std(format_json(event, Context()));
  const std::string baseline_text = to_std(format_text(event, Context()));
  const char       *saved         = std::setlocale(LC_ALL, nullptr);
  const std::string saved_copy    = saved ? saved : "C";
  if (std::setlocale(LC_NUMERIC, "ar_EG.UTF-8")) {
    EXPECT_EQ(to_std(format_json(event, Context())), baseline_json);
    EXPECT_EQ(to_std(format_text(event, Context())), baseline_text);
  }
  std::setlocale(LC_ALL, saved_copy.c_str());
}

TEST(TracingFormatJson, IdsAndBytesAreDeterministicHex) {
  const uint8_t bytes[]  = {0x00, 0x0f, 0x10, 0x7f, 0x80, 0xff};
  const Field   fields[] = {
    {"bytes", Span<const uint8_t>(bytes, sizeof(bytes))},
    {"empty", Span<const uint8_t>(nullptr, 0)},
  };
  const Event       event(Metadata(Level::Debug), "m", Fields(fields), 1);
  const std::string json =
    to_std(format_json(event, Context(0x1, 0xffffffff, 0xabcdef0123456789ull)));
  EXPECT_NE(json.find("\"trace_id\":\"0x1\""), std::string::npos);
  EXPECT_NE(json.find("\"span_id\":\"0xffffffff\""), std::string::npos);
  EXPECT_NE(json.find("\"parent_id\":\"0xabcdef0123456789\""), std::string::npos);
  EXPECT_NE(json.find("\"bytes\":\"0x000f107f80ff\""), std::string::npos);
  EXPECT_NE(json.find("\"empty\":\"0x\""), std::string::npos);
}

TEST(TracingFormatJson, EscapesQuotesBackslashesControlsAndUnicodeLineSeparators) {
  const char message[] = {
    '"', '\\', '\b', '\f', '\n', '\r', '\t', '\0', '\x01',
  };
  const char unicode[] = {
    static_cast<char>(0xc2), static_cast<char>(0x85), static_cast<char>(0xe2),
    static_cast<char>(0x80), static_cast<char>(0xa8), static_cast<char>(0xe2),
    static_cast<char>(0x80), static_cast<char>(0xa9),
  };
  const Field       fs[] = {{"text", Text(unicode, sizeof(unicode))}};
  const Event       event(Metadata(Level::Info), Text(message, sizeof(message)), Fields(fs), 0);
  const std::string json             = to_std(format_json(event, Context()));
  const std::string expected_message = "\"message\":\"\\\"\\\\\\b\\f\\n\\r\\t\\u0000\\u0001\"";
  EXPECT_NE(json.find(expected_message), std::string::npos) << json;
  EXPECT_NE(json.find("\\u0085\\u2028\\u2029"), std::string::npos);
  EXPECT_EQ(json.find('\n'), std::string::npos);
  EXPECT_EQ(json.find('\r'), std::string::npos);
}

TEST(TracingFormatJson, PreservesValidUtf8AndReplacesMalformedBytes) {
  const char valid[] = {
    static_cast<char>(0xe4), static_cast<char>(0xb8), static_cast<char>(0xad),
    static_cast<char>(0xf0), static_cast<char>(0x9f), static_cast<char>(0x98),
    static_cast<char>(0x80),
  };
  const char malformed[] = {
    static_cast<char>(0x80), static_cast<char>(0xc0), static_cast<char>(0xaf),
    static_cast<char>(0xe2), static_cast<char>(0x82), static_cast<char>(0xed),
    static_cast<char>(0xa0), static_cast<char>(0x80), static_cast<char>(0xf5),
    static_cast<char>(0x80), static_cast<char>(0x80), static_cast<char>(0x80),
    static_cast<char>(0xff),
  };
  const Field fs[] = {
    {"valid", Text(valid, sizeof(valid))},
    {"bad", Text(malformed, sizeof(malformed))},
    {Text(malformed, sizeof(malformed)), 1},
  };
  const Event       event(Metadata(Level::Info), Text(valid, sizeof(valid)), Fields(fs), 0);
  const std::string json = to_std(format_json(event, Context()));
  ASSERT_NE(json.find(valid, 0, sizeof(valid)), std::string::npos);
  std::string replacement;
  for (size_t i = 0; i < sizeof(malformed); ++i)
    replacement.append("\xef\xbf\xbd");
  EXPECT_NE(json.find("\"bad\":\"" + replacement + "\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"" + replacement + "\":1"), std::string::npos) << json;
  EXPECT_EQ(json.find("\xff"), std::string::npos);
}

TEST(TracingFormatJson, DuplicateKeysKeepLastValueOnce) {
  const Field fs[] = {
    {"a", 1}, {"b", "first"}, {"a", 2}, {"b", "second"}, {"a", 3},
  };
  const Event event(Metadata(Level::Info), "m", Fields(fs), 0);
  EXPECT_EQ(to_std(format_json(event, Context())),
            "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"m\","
            "\"fields\":{\"b\":\"second\",\"a\":3}}");
}

TEST(TracingFormatJson, DuplicateKeysHandleEmbeddedNul) {
  const char  key1[] = {'a', '\0', 'b'};
  const char  key2[] = {'a', '\0', 'c'};
  const Field fs[]   = {
    {Text(key1, sizeof(key1)), 1},
    {Text(key2, sizeof(key2)), 2},
    {Text(key1, sizeof(key1)), 3},
  };
  const Event       event(Metadata(Level::Info), "", Fields(fs), 0);
  const std::string json = to_std(format_json(event, Context()));
  EXPECT_EQ(json, "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"\","
                  "\"fields\":{\"a\\u0000c\":2,\"a\\u0000b\":3}}");
}

TEST(TracingFormatJson, CanonicalDuplicateKeysUseReplacementCharacters) {
  const Field fs[] = {
    {Text("\xff", 1), 1},
    {Text("\xfe", 1), 2},
    {Text("\xef\xbf\xbd", 3), 3},
  };
  const Event event(Metadata(Level::Info), "malformed keys", Fields(fs), 55);
  EXPECT_EQ(to_std(format_json(event, Context())),
            "{\"timestamp_ns\":55,\"level\":\"INFO\",\"message\":\"malformed keys\","
            "\"fields\":{\"\xef\xbf\xbd\":3}}");
  EXPECT_EQ(to_std(format_text(event, Context())),
            "timestamp_ns=55 level=INFO message=\"malformed keys\" \xef\xbf\xbd=3");
}

TEST(TracingFormatJson, CanonicalDuplicateKeysCoverTruncatedAndOverlongBytes) {
  const Field fs[] = {
    {Text("\xe2\x82", 2), 1},
    {Text("\xef\xbf\xbd", 3), 2},
    {Text("\xc0\xaf", 2), 3},
    {Text("\xef\xbf\xbd", 3), 4},
  };
  const Event event(Metadata(Level::Info), "", Fields(fs), 0);
  EXPECT_EQ(to_std(format_json(event, Context())),
            "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"\","
            "\"fields\":{\"\xef\xbf\xbd\xef\xbf\xbd\":3,\"\xef\xbf\xbd\":4}}");
}

TEST(TracingFormatJson, CanonicalDuplicateKeysGroupSequences) {
  const Field fs[] = {
    {Text("\xff\xfe", 2), 1}, {Text("\xef\xbf\xbd\xef\xbf\xbd", 6), 2}, {Text("\xff", 1), 3},
    {Text("?", 1), 4},        {Text("\x80\xef\xbf\xbd", 4), 5},
  };
  const Event event(Metadata(Level::Info), "", Fields(fs), 0);
  EXPECT_EQ(to_std(format_json(event, Context())),
            "{\"timestamp_ns\":0,\"level\":\"INFO\",\"message\":\"\","
            "\"fields\":{\"\xef\xbf\xbd\":3,\"?\":4,\"\xef\xbf\xbd\xef\xbf\xbd\":5}}");
}

TEST(TracingFormatJson, LargePayloadIsNotTruncated) {
  std::string message(8192, 'm');
  std::string value(16384, 'v');
  const Field fs[] = {{"big", Text(value.data(), value.size())}};
  const Event event(Metadata(Level::Info), Text(message.data(), message.size()), Fields(fs), 9);
  const std::string json = to_std(format_json(event, Context()));
  EXPECT_NE(json.find(message), std::string::npos);
  EXPECT_NE(json.find(value), std::string::npos);
  EXPECT_EQ(json.back(), '}');
}

TEST(TracingFormatText, MinimalRecordHasNoTrailingNewline) {
  const Event       event(Metadata(Level::Info), "hello", Fields(), 0);
  const std::string text = to_std(format_text(event, Context()));
  EXPECT_EQ(text, "timestamp_ns=0 level=INFO message=\"hello\"");
  ASSERT_FALSE(text.empty());
  EXPECT_NE(text.back(), '\n');
  EXPECT_EQ(text.find('\n'), std::string::npos);
}

TEST(TracingFormatText, OptionalMetadataFieldsAndIds) {
  const Field fs[] = {
    {"n", 42},
    {"s", "ok"},
    {"b", true},
    {"nil", nullptr},
    {"bytes", Span<const uint8_t>(nullptr, 0)},
  };
  const Event   event(Metadata(Level::Warn, "svc", "file.cc", 17), "msg", Fields(fs), 1234);
  const Context context(0xabc, 0xdef, 1);
  EXPECT_EQ(to_std(format_text(event, context)),
            "timestamp_ns=1234 level=WARN message=\"msg\" target=\"svc\" file=\"file.cc\" "
            "line=17 trace_id=0xabc span_id=0xdef parent_id=0x1 n=42 s=\"ok\" b=true nil=null "
            "bytes=0x");
}

TEST(TracingFormatText, EscapesQuotesControlsNulAndLineSeparators) {
  const char message[] = {'"', '\\', '\b', '\f', '\n', '\r', '\t', '\0', '\x7f'};
  const char unicode[] = {
    static_cast<char>(0xc2), static_cast<char>(0x85), static_cast<char>(0xe2),
    static_cast<char>(0x80), static_cast<char>(0xa8), static_cast<char>(0xe2),
    static_cast<char>(0x80), static_cast<char>(0xa9),
  };
  const Field       fs[] = {{"k\n", "v\t"}};
  const Event       event(Metadata(Level::Info, Text(unicode, sizeof(unicode)), "f\n", 1),
                          Text(message, sizeof(message)), Fields(fs), 0);
  const std::string text = to_std(format_text(event, Context()));
  const std::string expected =
    "timestamp_ns=0 level=INFO message=\"\\\"\\\\\\b\\f\\n\\r\\t\\x00\\x7f\" "
    "target=\"\\u0085\\u2028\\u2029\" file=\"f\\n\" line=1 k\\x0a=\"v\\t\"";
  EXPECT_EQ(text, expected);
  EXPECT_NE(text.find("target=\""), std::string::npos);
  EXPECT_NE(text.find("\\u0085"), std::string::npos);
  EXPECT_NE(text.find("\\u2028"), std::string::npos);
  EXPECT_NE(text.find("\\u2029"), std::string::npos);
  EXPECT_NE(text.find("file=\"f\\n\""), std::string::npos);
  EXPECT_EQ(text.find('\n'), std::string::npos);
  EXPECT_EQ(text.find('\r'), std::string::npos);
  EXPECT_EQ(text.find('\t'), std::string::npos);
  EXPECT_NE(text.find("\\x00"), std::string::npos);
}

TEST(TracingFormatText, NonFiniteAndFiniteFloats) {
  const Field fs[] = {
    {"nan", std::numeric_limits<double>::quiet_NaN()},
    {"pos", std::numeric_limits<double>::infinity()},
    {"neg", -std::numeric_limits<double>::infinity()},
    {"zero", 0.0},
    {"negzero", -0.0},
    {"frac", 1.5},
  };
  const Event       event(Metadata(Level::Info), "", Fields(fs), 0);
  const std::string text = to_std(format_text(event, Context()));
  EXPECT_EQ(text, "timestamp_ns=0 level=INFO message=\"\" nan=nan pos=+inf neg=-inf "
                  "zero=0.0 negzero=-0.0 frac=1.5");
}

TEST(TracingFormatText, DuplicateKeysKeepLastValueInLastOrder) {
  const Field fs[] = {
    {"a", 1},
    {"b", "first"},
    {"a", 2},
  };
  const Event event(Metadata(Level::Info), "m", Fields(fs), 0);
  EXPECT_EQ(to_std(format_text(event, Context())),
            "timestamp_ns=0 level=INFO message=\"m\" b=\"first\" a=2");
}

TEST(TracingFormatText, InvalidUtf8BecomesReplacementAndKeysStaySingleToken) {
  const char  malformed[] = {static_cast<char>(0xff), static_cast<char>(0xc0),
                             static_cast<char>(0xaf)};
  const char  key[]       = {'w', ' ', 'x', '\0'};
  const Field fs[]        = {
    {Text(key, sizeof(key)), Text(malformed, sizeof(malformed))},
  };
  const Event       event(Metadata(Level::Info), Text(malformed, sizeof(malformed)), Fields(fs), 0);
  const std::string text = to_std(format_text(event, Context()));
  EXPECT_NE(text.find("message=\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""), std::string::npos);
  EXPECT_NE(text.find(" w\\x20x\\x00=\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""), std::string::npos);
}

TEST(TracingFormatText, LargePayloadIsNotTruncated) {
  std::string       value(16384, 'v');
  const Field       fs[] = {{"big", Text(value.data(), value.size())}};
  const Event       event(Metadata(Level::Info), "m", Fields(fs), 1);
  const std::string text = to_std(format_text(event, Context()));
  EXPECT_NE(text.find(value), std::string::npos);
  EXPECT_EQ(text.size(),
            value.size() + std::strlen("timestamp_ns=1 level=INFO message=\"m\" big=\"\""));
}

TEST(TracingFormatText, DuplicateFieldsRenderOnlyEffectiveEntries) {
  const Field fs[] = {
    {"a", 1}, {"a", 2}, {"a", 3}, {"b", "text"}, {"b", "more"},
  };
  const Event event(Metadata(Level::Info), "m", Fields(fs), 5);
  EXPECT_EQ(to_std(format_text(event, Context())),
            "timestamp_ns=5 level=INFO message=\"m\" a=3 b=\"more\"");
}

TEST(TracingFormatBuffer, ReusableEscapingPrimitives) {
  xpp::tracing::_::FormatBuffer out(16);
  out.append_literal("{\"id\":\"");
  out.append_hex_id(0x2a);
  out.append_literal("\",\"count\":");
  out.append_uint(18446744073709551615ull);
  out.append_literal(",\"text\":");
  xpp::tracing::_::append_json_text(out, Text("a\n\xe4\xb8\xad"));
  out.append('}');
  EXPECT_EQ(to_std(out.finish()),
            "{\"id\":\"0x2a\",\"count\":18446744073709551615,\"text\":\"a\\n中\"}");
}

} // namespace
