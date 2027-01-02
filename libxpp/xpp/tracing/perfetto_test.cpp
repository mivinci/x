/*
 * perfetto_test.cpp - Chrome Trace Event JSON Perfetto output tests.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>

#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/test.h>
#include <xpp/tracing/context.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/field.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/layer.h>
#include <xpp/tracing/perfetto.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/tracing/trace_context.h>

#include <x/base/trace.h>
#include <x/json/json.h>

namespace {

using xpp::Arc;
using xpp::Option;
using xpp::Span;
using xpp::String;
using xpp::io::ErrorKind;
using xpp::io::Result;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::OwnedEvent;
using xpp::tracing::Perfetto;
using xpp::tracing::SpanData;
using xpp::tracing::SpanId;
using xpp::tracing::Stats;
using xpp::tracing::Text;
using xpp::tracing::TraceContext;
using xpp::tracing::TraceId;
using xpp::tracing::Value;
using xpp::tracing::_::Layer;

unsigned next_serial() {
  static std::atomic<unsigned> serial(0);
  return serial.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::string temp_path(const char *name) {
  std::ostringstream out;
  auto               scratch = xpp::test::temp_dir();
  if (!scratch) {
    ADD_FAILURE() << "create scratch directory: " << scratch.unwrap_err();
    return {};
  }
  out << scratch->to_c_string().unwrap().c_str() << "/xpp_perfetto_" << name << "_"
      << static_cast<long>(getpid()) << "_" << next_serial() << ".json";
  return out.str();
}

struct TempFile {
  explicit TempFile(const char *name) : path(temp_path(name)) {
    std::remove(path.c_str());
  }
  ~TempFile() {
    std::remove(path.c_str());
  }
  std::string path;
};

std::string read_file(const std::string &path) {
  std::ifstream      input(path, std::ios::binary);
  std::ostringstream out;
  out << input.rdbuf();
  return out.str();
}

std::string to_std(const String &text) {
  return std::string(reinterpret_cast<const char *>(text.as_bytes().data()),
                     text.as_bytes().size());
}

bool has(const std::string &text, const std::string &needle) {
  return text.find(needle) != std::string::npos;
}

#if X_TRACING
std::string hex_id(uint64_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << value;
  return out.str();
}

size_t count_of(const std::string &text, const std::string &needle) {
  size_t count = 0;
  for (size_t at = text.find(needle); at != std::string::npos;
       at        = text.find(needle, at + needle.size()))
    ++count;
  return count;
}
#endif

void expect_kind(const Result<void> &result, ErrorKind kind) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
}

Layer make_layer(const std::string &path, double rate = 1.0, size_t records = 8192,
                 size_t bytes = 8 * 1024 * 1024) {
  return Layer::make<Perfetto>(
    xpp::tracing::perfetto(path.c_str()).sample(rate).capacity(records, bytes));
}

void send_event(Layer &layer, const Event &event, const Context &context = Context()) {
  Option<Arc<OwnedEvent>> shared;
  layer.event(event, context, shared);
}

TEST(PerfettoTest, MoveDefaultsAndValidation) {
  static_assert(!std::is_copy_constructible<Perfetto>::value, "Perfetto must be move-only");
  static_assert(!std::is_copy_assignable<Perfetto>::value, "Perfetto must be move-only");
  static_assert(std::is_move_constructible<Perfetto>::value, "Perfetto must be movable");
  static_assert(std::is_move_assignable<Perfetto>::value, "Perfetto must be movable");
  EXPECT_EQ(xpp::tracing::_::kPerfettoDefaultRecords, 8192u);
  EXPECT_EQ(xpp::tracing::_::kPerfettoDefaultBytes, 8u * 1024u * 1024u);
  Perfetto config = xpp::tracing::perfetto("unused.json");
  EXPECT_DOUBLE_EQ(config.sample_rate(), 1.0);
  config.sample(0.25).capacity(4, 4096);
  EXPECT_DOUBLE_EQ(config.sample_rate(), 0.25);

  TempFile file("validation");
  expect_kind(Layer::make<Perfetto>(xpp::tracing::perfetto(nullptr)).open(),
              ErrorKind::InvalidInput);
  expect_kind(make_layer("").open(), ErrorKind::InvalidInput);
  for (double rate :
       {-0.01, 1.01, std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()})
    expect_kind(make_layer(file.path, rate).open(), ErrorKind::InvalidInput);
  expect_kind(make_layer(file.path, 1.0, 0, 1024).open(), ErrorKind::InvalidInput);
  expect_kind(make_layer(file.path, 1.0, 1, 0).open(), ErrorKind::InvalidInput);
  expect_kind(make_layer(temp_path("missing") + "/no-such-dir/out.json").open(),
              ErrorKind::NotFound);
  Layer output = make_layer(file.path);
  ASSERT_TRUE(output.open().is_ok());
  expect_kind(output.open(), ErrorKind::AlreadyExists);
  ASSERT_TRUE(output.barrier(true).await().is_ok());
}

TEST(PerfettoTest, RealFileLifecycleEventShapeAndEscapes) {
  TempFile file("events");
  {
    std::ofstream stale(file.path, std::ios::binary);
    stale << "stale";
  }
  std::string path   = file.path;
  Layer       output = make_layer(path);
  path.assign(path.size(), 'x');
  EXPECT_TRUE(output.events());
#if X_TRACING
  EXPECT_TRUE(output.spans());
  EXPECT_TRUE(output.runtime());
#else
  EXPECT_FALSE(output.spans());
  EXPECT_FALSE(output.runtime());
#endif
  ASSERT_TRUE(output.open().is_ok());
  EXPECT_EQ(read_file(file.path), "[]");

  char        message[] = {'m', '"', '\\', '\n', '\r', '\t', '\0', static_cast<char>(0xff)};
  char        text[]    = {'s', '\0', static_cast<char>(0xff)};
  uint8_t     raw[]     = {0x00, 0x0a, 0xff};
  std::string expected;
  {
    const Field   fields[] = {{"raw", Span<const uint8_t>(raw, sizeof(raw))},
                              {"u64", UINT64_MAX},
                              {"i64", -42},
                              {"flag", true},
                              {"nothing", nullptr},
                              {"text", xpp::tracing::Value(Text(text, sizeof(text)))}};
    const Context context(UINT64_C(0x1234), UINT64_C(0x5678), UINT64_C(0x9abc));
    const Event   event(Metadata(Level::Warn, "svc", "unit.cc", 23), Text(message, sizeof(message)),
                        Fields(fields, 6), UINT64_C(9876543210));
#if X_TRACING
    expected = to_std(xpp::tracing::format_json(event, context));
#else
    expected = to_std(xpp::tracing::format_json(event, Context()));
#endif
    send_event(output, event, context);
  }
  std::memset(message, 'M', sizeof(message));
  std::memset(text, 'T', sizeof(text));
  std::memset(raw, 0xff, sizeof(raw));

  ASSERT_TRUE(output.barrier(false).await().is_ok());
  const std::string first = read_file(file.path);
  ASSERT_GT(first.size(), 2u);
  EXPECT_EQ(first.front(), '[');
  EXPECT_EQ(first.back(), ']');
  const std::string prefix =
    "{\"name\":\"m\\\"\\\\\\n\\r\\t\\u0000\xef\xbf\xbd\",\"cat\":\"xpp.event\","
    "\"ph\":\"i\",\"ts\":";
  ASSERT_GT(first.size(), prefix.size() + 1);
  EXPECT_EQ(first.compare(1, prefix.size(), prefix), 0) << first;
  size_t ts_end = prefix.size() + 1;
  while (ts_end < first.size() && first[ts_end] >= '0' && first[ts_end] <= '9')
    ++ts_end;
  EXPECT_GT(ts_end, prefix.size() + 1);
  ASSERT_LT(ts_end, first.size());
  EXPECT_EQ(first[ts_end], ',');
  EXPECT_TRUE(has(first, "\"pid\":"));
  EXPECT_FALSE(has(first, "\"pid\":\""));
  EXPECT_TRUE(has(first, ",\"tid\":"));
  EXPECT_FALSE(has(first, "\"tid\":\""));
  EXPECT_TRUE(has(first, ",\"s\":\"t\",\"args\":" + expected + "}")) << first;
  EXPECT_TRUE(has(first, "\\u0000"));
  EXPECT_TRUE(has(first, "\\n"));
  EXPECT_TRUE(has(first, "\\r"));
  EXPECT_TRUE(has(first, "\\t"));
  EXPECT_TRUE(has(first, "\xef\xbf\xbd"));
  EXPECT_TRUE(has(first, "\"raw\":\"0x000aff\""));
  EXPECT_TRUE(has(first, "\"text\":\"s\\u0000\xef\xbf\xbd\""));
  EXPECT_TRUE(has(first, "\"u64\":18446744073709551615"));
  EXPECT_TRUE(has(first, "\"i64\":-42"));
  EXPECT_TRUE(has(first, "\"flag\":true"));
  EXPECT_TRUE(has(first, "\"nothing\":null"));
#if X_TRACING
  EXPECT_TRUE(has(first, "\"trace_id\":\"0x1234\""));
  EXPECT_TRUE(has(first, "\"span_id\":\"0x5678\""));
  EXPECT_TRUE(has(first, "\"parent_id\":\"0x9abc\""));
#else
  EXPECT_FALSE(has(first, "trace_id"));
  EXPECT_FALSE(has(first, "span_id"));
  EXPECT_FALSE(has(first, "parent_id"));
#endif

  send_event(output, Event(Metadata(Level::Info), "after-flush", Fields(), 222));
  ASSERT_TRUE(output.barrier(true).await().is_ok());
  const std::string complete = read_file(file.path);
  ASSERT_FALSE(complete.empty());
  EXPECT_EQ(complete.front(), '[');
  EXPECT_EQ(complete.back(), ']');
  EXPECT_TRUE(has(complete, expected));
  EXPECT_TRUE(has(complete, "\"name\":\"after-flush\""));

  send_event(output, Event(Metadata(Level::Info), "after-close", Fields(), 333));
  const Stats stats = output.stats();
  EXPECT_EQ(stats.accepted, 2u);
  EXPECT_EQ(stats.dropped, 1u);
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(stats.pending_records, 0u);
  EXPECT_EQ(read_file(file.path), complete);
}

TEST(PerfettoTest, ZeroSamplingSilencesAllPayloads) {
  TempFile file("zero");
  Layer    output = make_layer(file.path, 0.0);
  ASSERT_TRUE(output.open().is_ok());
  const Event event(Metadata(Level::Info), "silent", Fields(), 1);
  send_event(output, event, Context(UINT64_C(0x11), UINT64_C(0x12), UINT64_C(0x13)));
  send_event(output, event);
#if X_TRACING
  const Field    fields[] = {{"k", "v"}};
  const SpanData span(Context(UINT64_C(0x21), UINT64_C(0x22), UINT64_C(0x23)), "silent span",
                      Fields(fields, 1), 7);
  output.new_span(span);
  output.record(UINT64_C(0x22), Fields(fields, 1));
  output.enter(UINT64_C(0x22));
  output.exit(UINT64_C(0x22));
  output.close_span(UINT64_C(0x22));
  xTraceRecord record = {};
  record.timestamp_ns = 5000;
  record.thread_id    = xTraceThreadId();
  record.trace_id     = UINT64_C(0x31);
  record.span_id      = UINT64_C(0x32);
  record.task_id      = UINT64_C(0x33);
  record.subject      = UINT64_C(0x34);
  record.value        = 9;
  record.kind         = xTraceKind_TaskPollBegin;
  output.runtime_record(record);
#endif
  ASSERT_TRUE(output.barrier(true).await().is_ok());
  EXPECT_EQ(read_file(file.path), "[]");
  const Stats stats = output.stats();
  EXPECT_EQ(stats.accepted, 0u);
  EXPECT_EQ(stats.dropped, 0u);
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(stats.pending_records, 0u);
}

TEST(PerfettoTest, CapacityRejectsOversizeAndWritesWithinBounds) {
  TempFile tight("tight");
  Layer    rejected = make_layer(tight.path, 1.0, 1, 1);
  ASSERT_TRUE(rejected.open().is_ok());
  send_event(rejected, Event(Metadata(Level::Info), "one", Fields(), 1));
  send_event(rejected, Event(Metadata(Level::Info), "two", Fields(), 2));
  ASSERT_TRUE(rejected.barrier(false).await().is_ok());
  const Stats rejected_stats = rejected.stats();
  EXPECT_EQ(rejected_stats.accepted, 0u);
  EXPECT_EQ(rejected_stats.dropped, 2u);
  EXPECT_EQ(rejected_stats.errors, 0u);
  EXPECT_EQ(rejected_stats.pending_records, 0u);
  EXPECT_EQ(read_file(tight.path), "[]");
  ASSERT_TRUE(rejected.barrier(true).await().is_ok());

  TempFile roomy("roomy");
  Layer    accepted = make_layer(roomy.path, 1.0, 8, 64 * 1024);
  ASSERT_TRUE(accepted.open().is_ok());
  send_event(accepted, Event(Metadata(Level::Info), "allowed-one", Fields(), 1));
  send_event(accepted, Event(Metadata(Level::Info), "allowed-two", Fields(), 2));
  ASSERT_TRUE(accepted.barrier(true).await().is_ok());
  const Stats accepted_stats = accepted.stats();
  EXPECT_EQ(accepted_stats.accepted, 2u);
  EXPECT_EQ(accepted_stats.dropped, 0u);
  EXPECT_EQ(accepted_stats.errors, 0u);
  EXPECT_EQ(accepted_stats.pending_records, 0u);
  const std::string contents = read_file(roomy.path);
  ASSERT_GT(contents.size(), 2u);
  EXPECT_EQ(contents.front(), '[');
  EXPECT_EQ(contents.back(), ']');
  EXPECT_TRUE(has(contents, "\"name\":\"allowed-one\""));
  EXPECT_TRUE(has(contents, "\"name\":\"allowed-two\""));
}

#if X_TRACING
TEST(PerfettoTest, TraceBindPreservesBothTraceHalvesAndLocalIds) {
  TempFile file("bind");
  auto     built = xpp::tracing::registry()
                 .distributed("checkout")
                 .with(xpp::tracing::perfetto(file.path.c_str()))
                 .build();
  ASSERT_TRUE(built.is_ok());

  // Both halves lose low bits if converted to a double.
  const TraceContext remote(UINT64_C(0xfedcba9876543211), UINT64_C(0x8000000000000001), 0xabc, 1);
  const auto span = xpp::tracing::Span::from_remote(*built, remote, "vendor=private", "request",
                                                    Fields(), xpp::tracing::SpanRole::HttpServer);
  ASSERT_TRUE(span);
  xpp::tracing::in_scope(*built, [&] {
    span.in_scope([&] {
      EXPECT_TRUE(xpp::tracing::current_context().distributed());
      EXPECT_EQ(xpp::tracing::current_span().tracestate(), "vendor=private");
    });
    EXPECT_TRUE(xpp::tracing::current_span().tracestate().empty());
    EXPECT_FALSE(xpp::tracing::current_context().distributed());
  });
  span.finish(204);
  ASSERT_TRUE(built->close().await().is_ok());

  const std::string contents = read_file(file.path);
  EXPECT_FALSE(has(contents, "vendor=private"));
  EXPECT_TRUE(has(contents, "\"trace_id\":\"fedcba98765432118000000000000001\""));
  EXPECT_TRUE(has(contents, "\"parent_id\":\"0000000000000abc\""));

  std::unique_ptr<xJson, decltype(&xJsonFree)> events(
    xJsonParseCopy(contents.data(), contents.size()), xJsonFree);
  ASSERT_TRUE(events);
  ASSERT_EQ(xJsonType(events.get()), XJSON_ARRAY);
  const xJson *bind = nullptr;
  const xJson *end  = nullptr;
  for (int i = 0; i < xJsonArraySize(events.get()); ++i) {
    const auto *args = xJsonObjectGet(xJsonArrayGet(events.get(), i), "args");
    if (!args || xJsonType(args) != XJSON_OBJECT) continue;
    const auto *kind = xJsonObjectGet(args, "kind");
    if (!kind || xJsonType(kind) != XJSON_STRING) continue;
    if (std::strcmp(xJsonString(kind), "trace.bind") == 0) bind = args;
    if (std::strcmp(xJsonString(kind), "span.end") == 0) end = args;
  }
  ASSERT_NE(bind, nullptr);
  const auto expect_id = [bind](const char *key, uint64_t expected) {
    const auto *field = xJsonObjectGet(bind, key);
    ASSERT_NE(field, nullptr) << key;
    ASSERT_EQ(xJsonType(field), XJSON_STRING) << key;
    EXPECT_EQ(xJsonString(field), hex_id(expected)) << key;
  };
  expect_id("trace_id", span.context().trace_id);
  expect_id("span_id", span.id());
  expect_id("subject", remote.trace_id_high);
  expect_id("value", remote.trace_id_low);
  ASSERT_NE(end, nullptr);
  const auto *status = xJsonObjectGet(end, "value");
  ASSERT_NE(status, nullptr);
  ASSERT_EQ(xJsonType(status), XJSON_INT);
  EXPECT_EQ(xJsonInt(status), 204);
}

TEST(PerfettoTest, WideSpanIdsSurviveGrowthDuplicateBeginAndReuse) {
  TempFile file("wide");
  Layer    output = make_layer(file.path);
  ASSERT_TRUE(output.open().is_ok());
  constexpr SpanId kSpanCount = 64;
  for (SpanId i = 1; i <= kSpanCount; ++i) {
    const SpanId id = (i << 32) | 7;
    output.new_span(SpanData(Context(1, id), "original", Fields(), 1));
  }

  const SpanId first = (UINT64_C(1) << 32) | 7;
  output.new_span(SpanData(Context(1, first), "duplicate", Fields(), 2));
  output.enter(first);
  output.close_span(first); // Close emits the pending exit with the original name.
  output.close_span(first);
  output.new_span(SpanData(Context(1, first), "reused", Fields(), 3));
  for (SpanId i = kSpanCount; i != 0; --i)
    output.close_span((i << 32) | 7);

  ASSERT_TRUE(output.barrier(true).await().is_ok());
  const Stats stats = output.stats();
  EXPECT_EQ(stats.dropped, 1u);
  EXPECT_EQ(stats.errors, 0u);
  const std::string contents = read_file(file.path);
  EXPECT_FALSE(has(contents, "duplicate"));
  EXPECT_EQ(count_of(contents, "\"name\":\"original\",\"cat\":\"xpp.span.enter\""), 2u);
  EXPECT_EQ(count_of(contents, "\"name\":\"reused\""), 2u);
  for (SpanId i = 1; i <= kSpanCount; ++i) {
    const SpanId id = (i << 32) | 7;
    EXPECT_EQ(count_of(contents, "\"id\":\"" + hex_id(id) + "\""), id == first ? 4u : 2u);
  }
}
#endif

TEST(PerfettoTest, NativeRecordsAndSpanActivities) {
#if X_TRACING
  TempFile file("native");
  Layer    output = make_layer(file.path);
  ASSERT_TRUE(output.open().is_ok());
  const uint64_t tid = xTraceThreadId();
  ASSERT_NE(tid, 0u);

  const TraceId trace_id = UINT64_C(0xfedcba9876543210);
  const SpanId  span_id  = UINT64_C(0xfedcba9876543211);
  xTraceRecord  record   = {};
  record.timestamp_ns    = UINT64_C(1234567890123);
  record.thread_id       = tid;
  record.trace_id        = trace_id;
  record.span_id         = span_id;
  record.task_id         = UINT64_C(0xfedcba9876543213);
  record.subject         = UINT64_C(0xfedcba9876543214);
  record.value           = UINT64_C(1234567890123456789);
  record.kind            = xTraceKind_TaskPollBegin;
  output.runtime_record(record);

  char           span_name[]   = "native-span";
  char           copied[]      = "copied";
  uint8_t        raw[]         = {0x01, 0x02};
  const Field    span_fields[] = {{"value", Text(copied)}, {"raw", Span<const uint8_t>(raw, 2)}};
  const SpanData span(Context(UINT64_C(0x7001), UINT64_C(0x7002), UINT64_C(0x7003)),
                      Text(span_name), Fields(span_fields, 2), UINT64_C(9876543210123));
  const Field    extra[] = {{"extra", 42}};
  output.new_span(span);
  std::memset(span_name, 'X', sizeof(span_name) - 1);
  copied[0] = 'Y';
  raw[0]    = 0xff;
  output.record(span.context.span_id, Fields(extra, 1));
  output.enter(span.context.span_id);
  output.exit(span.context.span_id);
  output.close_span(span.context.span_id);
  ASSERT_TRUE(output.barrier(true).await().is_ok());
  const std::string contents = read_file(file.path);
  ASSERT_GT(contents.size(), 2u);
  EXPECT_EQ(contents.front(), '[');
  EXPECT_EQ(contents.back(), ']');

  EXPECT_TRUE(has(contents, "{\"name\":\"task.poll.begin\",\"cat\":\"xpp.runtime\",\"ph\":\"i\","
                            "\"ts\":1234567890,\"pid\":"));
  EXPECT_TRUE(has(contents, ",\"tid\":" + std::to_string(tid) +
                              ",\"s\":\"t\",\"args\":{\"kind\":\"task.poll.begin\","
                              "\"timestamp_ns\":1234567890123,\"thread_id\":\"" +
                              hex_id(tid) + "\",\"trace_id\":\"" + hex_id(trace_id) +
                              "\",\"span_id\":\"" + hex_id(span_id) +
                              "\",\"task_id\":"
                              "\"0xfedcba9876543213\",\"subject\":\"0xfedcba9876543214\","
                              "\"value\":1234567890123456789}"));
  EXPECT_FALSE(has(contents, "\"pid\":\""));
  EXPECT_FALSE(has(contents, "\"tid\":\""));

  const std::string span_ids =
    "\"trace_id\":\"0x7001\",\"span_id\":\"0x7002\",\"parent_id\":\"0x7003\"";
  EXPECT_TRUE(has(contents, "{\"name\":\"native-span\",\"cat\":\"xpp.span\",\"ph\":\"b\","
                            "\"ts\":9876543210,\"pid\":"));
  EXPECT_TRUE(has(contents, ",\"id\":\"0x7002\",\"args\":{" + span_ids +
                              ",\"fields\":{\"value\":\"copied\",\"raw\":\"0x0102\"}}"));
  EXPECT_TRUE(has(contents, "{\"name\":\"native-span\",\"cat\":\"xpp.span.record\",\"ph\":\"i\""));
  EXPECT_TRUE(has(contents, "\"args\":{" + span_ids + ",\"fields\":{\"extra\":42}}"));
  EXPECT_TRUE(has(contents, "{\"name\":\"native-span\",\"cat\":\"xpp.span.enter\",\"ph\":\"b\""));
  EXPECT_TRUE(has(contents, "{\"name\":\"native-span\",\"cat\":\"xpp.span.enter\",\"ph\":\"e\""));
  EXPECT_EQ(count_of(contents, "\"id\":\"0x1\",\"args\":{" + span_ids + "}"), 2u);
  EXPECT_TRUE(has(contents, "{\"name\":\"native-span\",\"cat\":\"xpp.span\",\"ph\":\"e\""));
  EXPECT_TRUE(has(contents, ",\"id\":\"0x7002\",\"args\":{" + span_ids + "}"));
  EXPECT_FALSE(has(contents, "0xff02"));
#else
  SUCCEED();
#endif
}

} // namespace
