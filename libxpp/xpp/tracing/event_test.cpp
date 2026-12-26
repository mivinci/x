#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/tracing/event.h>

namespace {

using xpp::Arc;
using xpp::Bytes;
using xpp::Span;
using xpp::String;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::OwnedEvent;
using xpp::tracing::OwnedFields;
using xpp::tracing::SpanData;
using xpp::tracing::Text;
using xpp::tracing::Value;

void expect_text(Text actual, const char *expected, size_t size) {
  ASSERT_EQ(actual.size(), size);
  if (size) EXPECT_EQ(std::memcmp(actual.data(), expected, size), 0);
}

TEST(TracingLevel, AscendingNamesAndUnknownValue) {
  EXPECT_LT(static_cast<uint8_t>(Level::Trace), static_cast<uint8_t>(Level::Debug));
  EXPECT_LT(static_cast<uint8_t>(Level::Debug), static_cast<uint8_t>(Level::Info));
  EXPECT_LT(static_cast<uint8_t>(Level::Info), static_cast<uint8_t>(Level::Warn));
  EXPECT_LT(static_cast<uint8_t>(Level::Warn), static_cast<uint8_t>(Level::Error));
  EXPECT_STREQ(xpp::tracing::level_name(Level::Trace), "TRACE");
  EXPECT_STREQ(xpp::tracing::level_name(Level::Debug), "DEBUG");
  EXPECT_STREQ(xpp::tracing::level_name(Level::Info), "INFO");
  EXPECT_STREQ(xpp::tracing::level_name(Level::Warn), "WARN");
  EXPECT_STREQ(xpp::tracing::level_name(Level::Error), "ERROR");
  EXPECT_STREQ(xpp::tracing::level_name(static_cast<Level>(UCHAR_MAX)), "UNKNOWN");
}

TEST(TracingText, BorrowedEmptyAndEmbeddedNul) {
  EXPECT_EQ(Text().data(), nullptr);
  EXPECT_TRUE(Text(static_cast<const char *>(nullptr)).empty());
  const char bytes[] = {'a', '\0', 'b'};
  const Text text(bytes, sizeof(bytes));
  EXPECT_EQ(text.data(), bytes);
  expect_text(text, "a\0b", 3);
  EXPECT_EQ(text, Text("a\0b", 3));
  EXPECT_NE(text, Text("a"));
  EXPECT_TRUE(Text(bytes, 0).empty());
  EXPECT_TRUE(Text(bytes, 0) == Text());
}

TEST(TracingText, ConvertsXppStringAndStrWithoutValidation) {
  const char        raw[] = {'x', '\0', static_cast<char>(0xff)};
  xpp::Vec<uint8_t> bytes;
  for (size_t i = 0; i < sizeof(raw); ++i)
    bytes.push(static_cast<uint8_t>(raw[i]));
  const String string = String::from_utf8_unchecked(std::move(bytes));
  EXPECT_EQ(Text(string).data(), reinterpret_cast<const char *>(string.as_bytes().data()));
  expect_text(Text(string), raw, sizeof(raw));
  expect_text(Text(string.as_str()), raw, sizeof(raw));
  EXPECT_EQ(Text(string.as_str()).size(), string.len());
}

TEST(TracingValue, PreservesAllScalarWidthsAndFloatingValues) {
  EXPECT_EQ(Value(nullptr).kind(), xpp::tracing::Kind::Null);
  EXPECT_TRUE(Value(true).as_bool());
  EXPECT_EQ(Value(INT8_MIN).as_i64(), INT8_MIN);
  EXPECT_EQ(Value(INT16_MIN).as_i64(), INT16_MIN);
  EXPECT_EQ(Value(INT32_MIN).as_i64(), INT32_MIN);
  EXPECT_EQ(Value(INT64_MIN).as_i64(), INT64_MIN);
  EXPECT_EQ(Value(uint8_t{UINT8_MAX}).as_u64(), static_cast<uint64_t>(UINT8_MAX));
  EXPECT_EQ(Value(uint16_t{UINT16_MAX}).as_u64(), static_cast<uint64_t>(UINT16_MAX));
  EXPECT_EQ(Value(UINT32_MAX).as_u64(), UINT32_MAX);
  EXPECT_EQ(Value(UINT64_MAX).as_u64(), UINT64_MAX);
  EXPECT_FLOAT_EQ(Value(1.5f).as_f64(), 1.5);
  EXPECT_DOUBLE_EQ(Value(-2.25).as_f64(), -2.25);
  EXPECT_EQ(Value(static_cast<signed char>(-3)).as_i64(), -3);
  EXPECT_EQ(Value(static_cast<unsigned char>(3)).kind(), xpp::tracing::Kind::U64);
  EXPECT_TRUE(std::isnan(Value(std::numeric_limits<double>::quiet_NaN()).as_f64()));
}

TEST(TracingValue, RejectsAccidentalPointerConversions) {
  static_assert(!std::is_constructible<Value, int *>::value, "pointer must not become bool");
  static_assert(std::is_constructible<Value, const char *>::value, "C strings remain supported");
  static_assert(!std::is_constructible<Value, bool *>::value, "data pointers are not scalars");
  static_assert(std::is_constructible<Value, std::nullptr_t>::value, "nullptr is Null");
  static_assert(!std::is_constructible<Text, const uint8_t *>::value,
                "binary data needs an explicit span");
}

TEST(TracingValue, BorrowsTextAndMutableBytes) {
  char mutable_text[] = "mutable";
  EXPECT_EQ(Value(mutable_text).kind(), xpp::tracing::Kind::String);
  EXPECT_EQ(Value(mutable_text).as_string(), Text("mutable"));

  const String string = String::from_utf8("a\0b", 3).unwrap();
  const Value  text(string);
  ASSERT_EQ(text.kind(), xpp::tracing::Kind::String);
  expect_text(text.as_string(), "a\0b", 3);

  uint8_t     bytes[] = {0, 1, 2};
  const Value binary((Span<uint8_t>(bytes)));
  ASSERT_EQ(binary.kind(), xpp::tracing::Kind::Bytes);
  EXPECT_EQ(binary.as_bytes().data(), bytes);
  EXPECT_EQ(binary.as_bytes().size(), sizeof(bytes));
  Bytes       owner = Bytes::from(bytes, sizeof(bytes));
  const Value borrowed(owner);
  EXPECT_EQ(borrowed.as_bytes().data(), owner.data());
  const Value null_bytes(Span<const uint8_t>(nullptr, 0));
  EXPECT_TRUE(null_bytes.as_bytes().empty());
}

TEST(TracingFields, InitializerListLastDuplicateWins) {
  const Field source[] = {{"key", 1}, {"other", true}, {"key", 2}};
  const Event event(Metadata(Level::Info, "app", "file.cc", 9), "message", Fields(source), 1234);
  EXPECT_EQ(event.level(), Level::Info);
  EXPECT_EQ(event.metadata().line, 9u);
  expect_text(event.metadata().target, "app", 3);
  EXPECT_STREQ(event.metadata().file, "file.cc");
  EXPECT_EQ(event.timestamp_ns(), 1234u);
  expect_text(event.message(), "message", 7);
  ASSERT_EQ(event.fields().size(), 3u);
  ASSERT_NE(event.find("key"), nullptr);
  EXPECT_EQ(event.find("key")->as_i64(), 2);
  EXPECT_EQ(event.find("missing"), nullptr);
}

TEST(TracingFields, EmptyValuesSurviveSnapshot) {
  const Field       source[] = {{"empty", ""},
                                {"null", nullptr},
                                {"zeroes", Span<const uint8_t>(nullptr, 0)},
                                {"false", false}};
  const OwnedFields owned{Fields(source)};
  ASSERT_EQ(owned.view().size(), 4u);
  EXPECT_TRUE(owned.view()[0].value.as_string().empty());
  EXPECT_EQ(owned.view()[1].value.kind(), xpp::tracing::Kind::Null);
  EXPECT_TRUE(owned.view()[2].value.as_bytes().empty());
  EXPECT_FALSE(owned.view()[3].value.as_bool());
  EXPECT_GE(owned.size_bytes(), sizeof(source));
}

TEST(TracingSnapshot, DeepCopiesMutableAliasesAndTemporarySources) {
  char        key[]     = {'k', '\0', 'y'};
  char        text[]    = {'v', '\0', 'x'};
  char        message[] = {'m', '\0', 's', 'g'};
  char        target[]  = "target";
  char        file[]    = "source.cc";
  uint8_t     binary[]  = {1, 0, 2, 0xff};
  const Field source[] = {{Text(key, 3), Value(Text(text, 3))}, {"payload", Span<uint8_t>(binary)}};
  const Event event(Metadata(Level::Debug, target, file, 11), Text(message, sizeof(message)),
                    Fields(source), 987654321);
  OwnedEvent  owned(event, Context(0xabc, 0xdef, 0x123));

  key[0]     = 'X';
  text[0]    = 'X';
  message[0] = 'X';
  target[0]  = 'X';
  file[0]    = 'X';
  binary[0]  = 99;

  expect_text(owned.event().fields()[0].key, "k\0y", 3);
  expect_text(owned.event().fields()[0].value.as_string(), "v\0x", 3);
  expect_text(owned.event().message(), "m\0sg", 4);
  expect_text(owned.event().metadata().target, "target", 6);
  EXPECT_STREQ(owned.event().metadata().file, "source.cc");
  ASSERT_EQ(owned.event().fields()[1].value.as_bytes().size(), sizeof(binary));
  EXPECT_EQ(owned.event().fields()[1].value.as_bytes()[0], 1);
  EXPECT_EQ(owned.context().trace_id, 0xabcu);
  EXPECT_EQ(owned.context().span_id, 0xdefu);
  EXPECT_EQ(owned.context().parent_id, 0x123u);
  EXPECT_GT(owned.size_bytes(), sizeof(Event));

  char        empty_file[] = "";
  const Event empty_name(Metadata(Level::Info, Text(), empty_file), Text(), Fields(), 0);
  OwnedEvent  empty_copy(empty_name, Context());
  EXPECT_EQ(empty_copy.event().metadata().file[0], '\0');
  EXPECT_NE(empty_copy.event().metadata().file, nullptr);
  EXPECT_STREQ(empty_copy.event().metadata().file, "");
}

OwnedEvent temporary_snapshot() {
  return OwnedEvent(Event(Metadata(Level::Info, Text("temporary"), "file"),
                          Text("temporary message"),
                          xpp::tracing::fields({{"text", Text("temporary value")}}), 42),
                    Context(11, 22));
}

TEST(TracingSnapshot, TemporaryInputsAndMovePreserveOneOwnership) {
  OwnedEvent first = temporary_snapshot();
  OwnedEvent second(std::move(first));
  expect_text(second.event().message(), "temporary message", 17);
  expect_text(second.event().metadata().target, "temporary", 9);
  expect_text(second.event().find("text")->as_string(), "temporary value", 15);
  EXPECT_EQ(second.context().span_id, 22u);
  const size_t size  = second.size_bytes();
  OwnedEvent   third = std::move(second);
  EXPECT_EQ(third.size_bytes(), size);
  expect_text(third.event().message(), "temporary message", 17);

  first = temporary_snapshot();
  first = std::move(third);
  expect_text(first.event().message(), "temporary message", 17);
  Arc<OwnedEvent> shared = Arc<OwnedEvent>::make(std::move(first));
  EXPECT_EQ(shared->event().timestamp_ns(), 42u);
}

TEST(TracingSnapshot, EmptyAndScalarOnlySnapshotsDoNotBorrow) {
  const Field scalar[] = {{"number", UINT64_MAX}};
  OwnedFields fields{Fields(scalar)};
  OwnedFields moved(std::move(fields));
  ASSERT_EQ(moved.view().size(), 1u);
  EXPECT_EQ(moved.view()[0].value.as_u64(), UINT64_MAX);

  OwnedEvent empty(Event(Metadata(Level::Trace), Text(), Fields(), 0), Context());
  EXPECT_TRUE(empty.event().fields().empty());
  EXPECT_TRUE(empty.event().message().empty());
  EXPECT_EQ(empty.event().metadata().file, nullptr);
  EXPECT_EQ(empty.size_bytes(), 0u);

  OwnedEvent assignment(Event(Metadata(Level::Warn, "new", "", 7), "new", Fields(scalar), 8),
                        Context(1));
  assignment = std::move(empty);
  EXPECT_EQ(assignment.event().level(), Level::Trace);
  EXPECT_TRUE(assignment.event().fields().empty());
}

TEST(TracingSnapshot, InvalidNullViewsAndOverflowAreRejected) {
  EXPECT_DEATH({ (void)OwnedFields(Fields(nullptr, 1)); }, "");
  EXPECT_DEATH({ (void)OwnedFields(Fields(nullptr, SIZE_MAX)); }, "");
  EXPECT_DEATH(
    {
      const Field bad[] = {Field("long", Text("value", SIZE_MAX))};
      (void)OwnedFields{Fields(bad)};
    },
    "");
  EXPECT_DEATH({ (void)Text(nullptr, 1); }, "");
  EXPECT_DEATH(
    {
      const Field bad[] = {Field(Text(nullptr, 1), 1)};
      (void)OwnedFields(Fields(bad));
    },
    "");
  EXPECT_DEATH(
    {
      const Field bad[] = {Field("bad", Value(Span<const uint8_t>(nullptr, 1)))};
      (void)OwnedFields(Fields(bad));
    },
    "");
}

TEST(TracingSpanData, HasBorrowedPublicDataAndMonotonicStart) {
  const Context context = {};
  EXPECT_EQ(context.trace_id, 0u);
  const Field fields[] = {{"worker", 7}};
  SpanData    span(Context(1, 2, 3), "request", Fields(fields), 999);
  EXPECT_EQ(span.context.trace_id, 1u);
  EXPECT_EQ(span.context.parent_id, 3u);
  EXPECT_EQ(span.name, Text("request"));
  EXPECT_EQ(span.fields.data(), fields);
  EXPECT_EQ(span.started_ns, 999u);
}

} // namespace
