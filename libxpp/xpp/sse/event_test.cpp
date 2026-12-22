/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/sse/event.h>
#include <xpp/vec.h>

namespace xpp {
namespace sse {
namespace {

constexpr size_t kDefaultMaxEventBytes = 1024 * 1024;

struct Batch {
  bool             ok = true;
  http::Error      error;
  Vec<Event>       events;
  Option<uint64_t> retry_ms;
  String           last_event_id;
  bool             has_last_event_id = false;
};

void feed(Decoder &decoder, const uint8_t *bytes, size_t len, Batch &out) {
  for (size_t i = 0; i < len; ++i) {
    auto pushed = decoder.push(bytes[i]);
    if (pushed.is_err()) {
      out.ok    = false;
      out.error = pushed.unwrap_err();
      return;
    }
    auto item = std::move(pushed).unwrap();
    if (item) out.events.push(std::move(item).unwrap());
  }
}

void feed_text(Decoder &decoder, const char *text, Batch &out) {
  feed(decoder, reinterpret_cast<const uint8_t *>(text), std::strlen(text), out);
}

void snapshot(const Decoder &decoder, Batch &out) {
  out.retry_ms          = decoder.retry_ms();
  out.last_event_id     = decoder.last_event_id();
  out.has_last_event_id = decoder.has_last_event_id();
}

void decode_bytes(const uint8_t *bytes, size_t len, Batch &out,
                  size_t max_event_bytes = kDefaultMaxEventBytes) {
  Decoder decoder(max_event_bytes);
  feed(decoder, bytes, len, out);
  snapshot(decoder, out);
}

void decode_text(const char *text, Batch &out, size_t max_event_bytes = kDefaultMaxEventBytes) {
  decode_bytes(reinterpret_cast<const uint8_t *>(text), std::strlen(text), out, max_event_bytes);
}

void expect_event(const Event &event, const char *data, const char *type) {
  EXPECT_EQ(event.data, data);
  EXPECT_EQ(event.event, type);
}

TEST(DecoderTest, DecodesFieldsAndDefaults) {
  Batch out;
  decode_text("data: hello\nevent: update\nid: 7\nretry: 1500\n\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], "hello", "update");
  ASSERT_TRUE(out.events[0].id.is_some());
  EXPECT_EQ(out.events[0].id.unwrap(), "7");
  ASSERT_TRUE(out.events[0].retry_ms.is_some());
  EXPECT_EQ(out.events[0].retry_ms.unwrap(), 1500u);
  EXPECT_TRUE(out.has_last_event_id);
  EXPECT_EQ(out.last_event_id, "7");
  ASSERT_TRUE(out.retry_ms.is_some());
  EXPECT_EQ(out.retry_ms.unwrap(), 1500u);

  Batch plain;
  decode_text("data: hello\n\n", plain);
  ASSERT_TRUE(plain.ok);
  ASSERT_EQ(plain.events.len(), 1u);
  expect_event(plain.events[0], "hello", "message");
  EXPECT_TRUE(plain.events[0].id.is_none());
  EXPECT_TRUE(plain.events[0].retry_ms.is_none());
  EXPECT_FALSE(plain.has_last_event_id);
  EXPECT_EQ(plain.last_event_id, "");
  EXPECT_TRUE(plain.retry_ms.is_none());
}

TEST(DecoderTest, StripsOneLeadingBomAtAnyByteBoundary) {
  const uint8_t one_bom[] = {0xEF, 0xBB, 0xBF, 'd', 'a', 't', 'a', ':', ' ', 'o', 'k', '\n', '\n'};
  Batch         out;
  decode_bytes(one_bom, sizeof(one_bom), out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], "ok", "message");

  const uint8_t two_boms[] = {0xEF, 0xBB, 0xBF, 0xEF, 0xBB, 0xBF, 'd',  'a',
                              't',  'a',  ':',  ' ',  'n',  'o',  '\n', '\n'};
  Batch         twice;
  decode_bytes(two_boms, sizeof(two_boms), twice);
  EXPECT_TRUE(twice.ok);
  EXPECT_EQ(twice.events.len(), 0u);
}

TEST(DecoderTest, HandlesLfCrAndCrLfLineEndings) {
  Batch out;
  decode_text("data: one\rdata: two\r\ndata: three\n\r\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], "one\ntwo\nthree", "message");

  Batch cr_only;
  decode_text("data: x\r\r", cr_only);
  ASSERT_TRUE(cr_only.ok);
  ASSERT_EQ(cr_only.events.len(), 1u);
  expect_event(cr_only.events[0], "x", "message");

  Batch crlf;
  decode_text("data: y\r\n\r\n", crlf);
  ASSERT_TRUE(crlf.ok);
  ASSERT_EQ(crlf.events.len(), 1u);
  expect_event(crlf.events[0], "y", "message");
}

TEST(DecoderTest, IgnoresLongCommentsAndUnknownFieldsWithinSmallLimit) {
  Decoder      decoder(8);
  Batch        out;
  Vec<uint8_t> padding;
  padding.resize(50000, 'x');

  feed_text(decoder, ":", out);
  feed(decoder, padding.data(), padding.size(), out);
  feed_text(decoder, "\nunknown: ", out);
  feed(decoder, padding.data(), padding.size(), out);
  feed_text(decoder, "\nno_colon_unknown\n?weird\ndata: hi\n\n", out);

  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], "hi", "message");
}

TEST(DecoderTest, StripsOnlyOneSpaceAndHandlesColonlessFields) {
  Batch out;
  decode_text("data:  two\ndata\nid\nevent: \n\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], " two\n", "message");
  ASSERT_TRUE(out.events[0].id.is_some());
  EXPECT_EQ(out.events[0].id.unwrap(), "");
  EXPECT_TRUE(out.has_last_event_id);
  EXPECT_EQ(out.last_event_id, "");
}

TEST(DecoderTest, JoinsMultilineDataAndDispatchesEmptyData) {
  Batch multi;
  decode_text("data: a\ndata: b\n\n", multi);
  ASSERT_TRUE(multi.ok);
  ASSERT_EQ(multi.events.len(), 1u);
  expect_event(multi.events[0], "a\nb", "message");

  Batch with_comment;
  decode_text("data: a\n: ignored\ndata: b\n\n", with_comment);
  ASSERT_TRUE(with_comment.ok);
  ASSERT_EQ(with_comment.events.len(), 1u);
  expect_event(with_comment.events[0], "a\nb", "message");

  Batch trailing_empty;
  decode_text("data: a\ndata\n\n", trailing_empty);
  ASSERT_TRUE(trailing_empty.ok);
  ASSERT_EQ(trailing_empty.events.len(), 1u);
  expect_event(trailing_empty.events[0], "a\n", "message");

  Batch empty_lines;
  decode_text("data:\ndata:\n\n", empty_lines);
  ASSERT_TRUE(empty_lines.ok);
  ASSERT_EQ(empty_lines.events.len(), 1u);
  expect_event(empty_lines.events[0], "\n", "message");

  Batch empty_named;
  decode_text("event: custom\ndata:\n\n", empty_named);
  ASSERT_TRUE(empty_named.ok);
  ASSERT_EQ(empty_named.events.len(), 1u);
  expect_event(empty_named.events[0], "", "custom");
}

TEST(DecoderTest, CommitsIdOnlyAtBlankLineAndRetainsIt) {
  Decoder decoder;
  Batch   first;
  feed_text(decoder, "id: one\ndata: a\n\n", first);
  ASSERT_TRUE(first.ok);
  ASSERT_EQ(first.events.len(), 1u);
  ASSERT_TRUE(first.events[0].id.is_some());
  EXPECT_EQ(first.events[0].id.unwrap(), "one");
  EXPECT_TRUE(decoder.has_last_event_id());
  EXPECT_EQ(decoder.last_event_id(), "one");

  Batch second;
  feed_text(decoder, "data: b\n\n", second);
  ASSERT_TRUE(second.ok);
  ASSERT_EQ(second.events.len(), 1u);
  ASSERT_TRUE(second.events[0].id.is_some());
  EXPECT_EQ(second.events[0].id.unwrap(), "one");
  EXPECT_EQ(decoder.last_event_id(), "one");

  Batch pending;
  feed_text(decoder, "id: two\ndata: c\n", pending);
  EXPECT_TRUE(pending.ok);
  EXPECT_EQ(pending.events.len(), 0u);
  EXPECT_TRUE(decoder.has_last_event_id());
  EXPECT_EQ(decoder.last_event_id(), "one");

  Batch committed;
  feed_text(decoder, "\n", committed);
  ASSERT_TRUE(committed.ok);
  ASSERT_EQ(committed.events.len(), 1u);
  expect_event(committed.events[0], "c", "message");
  ASSERT_TRUE(committed.events[0].id.is_some());
  EXPECT_EQ(committed.events[0].id.unwrap(), "two");
  EXPECT_EQ(decoder.last_event_id(), "two");
}

TEST(DecoderTest, HandlesIdResetAndEmbeddedNul) {
  Decoder decoder;
  Batch   control;
  feed_text(decoder, "id: old\nid:\n\n", control);
  ASSERT_TRUE(control.ok);
  EXPECT_EQ(control.events.len(), 0u);
  EXPECT_TRUE(decoder.has_last_event_id());
  EXPECT_EQ(decoder.last_event_id(), "");

  Batch after_reset;
  feed_text(decoder, "data: next\n\n", after_reset);
  ASSERT_TRUE(after_reset.ok);
  ASSERT_EQ(after_reset.events.len(), 1u);
  ASSERT_TRUE(after_reset.events[0].id.is_some());
  EXPECT_EQ(after_reset.events[0].id.unwrap(), "");

  const uint8_t invalid_only[] = {'i', 'd', ':', ' ', 'a', 0, 'b', '\n', '\n'};
  Batch         invalid;
  decode_bytes(invalid_only, sizeof(invalid_only), invalid);
  ASSERT_TRUE(invalid.ok);
  EXPECT_EQ(invalid.events.len(), 0u);
  EXPECT_FALSE(invalid.has_last_event_id);
  EXPECT_EQ(invalid.last_event_id, "");

  const uint8_t invalid_after_valid[] = {'i', 'd', ':', ' ', 'k', 'e', 'e',  'p',  '\n',
                                         'i', 'd', ':', ' ', 'b', 0,   'x',  '\n', 'd',
                                         'a', 't', 'a', ':', ' ', 'v', '\n', '\n'};
  Batch         kept;
  decode_bytes(invalid_after_valid, sizeof(invalid_after_valid), kept);
  ASSERT_TRUE(kept.ok);
  ASSERT_EQ(kept.events.len(), 1u);
  expect_event(kept.events[0], "v", "message");
  ASSERT_TRUE(kept.events[0].id.is_some());
  EXPECT_EQ(kept.events[0].id.unwrap(), "keep");
  EXPECT_TRUE(kept.has_last_event_id);
  EXPECT_EQ(kept.last_event_id, "keep");
}

TEST(DecoderTest, ParsesRetryAndUpdatesOnLineCompletion) {
  Decoder decoder;
  Batch   out;
  feed_text(decoder, "retry: 123\n", out);
  ASSERT_TRUE(out.ok);
  EXPECT_EQ(out.events.len(), 0u);
  ASSERT_TRUE(decoder.retry_ms().is_some());
  EXPECT_EQ(decoder.retry_ms().unwrap(), 123u);

  const uint64_t max = (std::numeric_limits<uint64_t>::max)();
  feed_text(decoder, "retry: 0\nretry: 18446744073709551615\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_TRUE(decoder.retry_ms().is_some());
  EXPECT_EQ(decoder.retry_ms().unwrap(), max);

  feed_text(decoder,
            "retry: 18446744073709551616\nretry: +1\nretry: -1\n"
            "retry:\nretry: 12x\nretry:  12\n",
            out);
  ASSERT_TRUE(out.ok);
  ASSERT_TRUE(decoder.retry_ms().is_some());
  EXPECT_EQ(decoder.retry_ms().unwrap(), max);

  feed_text(decoder, "retry: 0012\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_TRUE(decoder.retry_ms().is_some());
  EXPECT_EQ(decoder.retry_ms().unwrap(), 12u);

  feed_text(decoder, "retry: 900\n\n", out);
  ASSERT_TRUE(out.ok);
  EXPECT_EQ(out.events.len(), 0u);
  ASSERT_TRUE(decoder.retry_ms().is_some());
  EXPECT_EQ(decoder.retry_ms().unwrap(), 900u);

  feed_text(decoder, "data: x\n\n", out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  expect_event(out.events[0], "x", "message");
  ASSERT_TRUE(out.events[0].retry_ms.is_some());
  EXPECT_EQ(out.events[0].retry_ms.unwrap(), 900u);
}

TEST(DecoderTest, DecodesUtf8AndReplacesInvalidSequences) {
  const uint8_t valid[] = {'d',  'a',  't', 'a',  ':',  ' ',  0xC3, 0xA9, ' ', 0xE4,
                           0xB8, 0xAD, ' ', 0xF0, 0x9F, 0x98, 0x80, '\n', '\n'};
  Batch         out;
  decode_bytes(valid, sizeof(valid), out);
  ASSERT_TRUE(out.ok);
  ASSERT_EQ(out.events.len(), 1u);
  EXPECT_EQ(out.events[0].data, String::from_utf8("é 中 😀").unwrap());

  String one    = String::from_utf8("\xEF\xBF\xBD").unwrap();
  String two    = String::from_utf8("\xEF\xBF\xBD\xEF\xBF\xBD").unwrap();
  String three  = String::from_utf8("\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD").unwrap();
  String with_x = String::from_utf8("\xEF\xBF\xBDx").unwrap();

  const uint8_t lone_ff[] = {'d', 'a', 't', 'a', ':', ' ', 0xFF, '\n', '\n'};
  Batch         lone;
  decode_bytes(lone_ff, sizeof(lone_ff), lone);
  ASSERT_TRUE(lone.ok);
  ASSERT_EQ(lone.events.len(), 1u);
  EXPECT_EQ(lone.events[0].data, one);

  const uint8_t overlong[] = {'d', 'a', 't', 'a', ':', ' ', 0xC0, 0xAF, '\n', '\n'};
  Batch         overlong_out;
  decode_bytes(overlong, sizeof(overlong), overlong_out);
  ASSERT_TRUE(overlong_out.ok);
  ASSERT_EQ(overlong_out.events.len(), 1u);
  EXPECT_EQ(overlong_out.events[0].data, two);

  const uint8_t truncated_ascii[] = {'d', 'a', 't', 'a', ':', ' ', 0xE4, 0xB8, 'x', '\n', '\n'};
  Batch         truncated;
  decode_bytes(truncated_ascii, sizeof(truncated_ascii), truncated);
  ASSERT_TRUE(truncated.ok);
  ASSERT_EQ(truncated.events.len(), 1u);
  EXPECT_EQ(truncated.events[0].data, with_x);

  const uint8_t surrogate[] = {'d', 'a', 't', 'a', ':', ' ', 0xED, 0xA0, 0x80, '\n', '\n'};
  Batch         surrogate_out;
  decode_bytes(surrogate, sizeof(surrogate), surrogate_out);
  ASSERT_TRUE(surrogate_out.ok);
  ASSERT_EQ(surrogate_out.events.len(), 1u);
  EXPECT_EQ(surrogate_out.events[0].data, three);

  const uint8_t truncated_newline[] = {'d', 'a', 't', 'a', ':', ' ', 0xE2, 0x82, '\n', '\n'};
  Batch         truncated_lf;
  decode_bytes(truncated_newline, sizeof(truncated_newline), truncated_lf);
  ASSERT_TRUE(truncated_lf.ok);
  ASSERT_EQ(truncated_lf.events.len(), 1u);
  EXPECT_EQ(truncated_lf.events[0].data, one);
}

TEST(DecoderTest, DiscardsIncompleteEventAtEof) {
  Decoder decoder;
  Batch   out;
  feed_text(decoder, "id: pending\ndata: incomplete\n", out);
  ASSERT_TRUE(out.ok);
  EXPECT_EQ(out.events.len(), 0u);
  EXPECT_FALSE(decoder.has_last_event_id());
  EXPECT_EQ(decoder.last_event_id(), "");

  Decoder no_final_newline;
  Batch   out2;
  feed_text(no_final_newline, "data: no-eol", out2);
  EXPECT_TRUE(out2.ok);
  EXPECT_EQ(out2.events.len(), 0u);
  EXPECT_FALSE(no_final_newline.has_last_event_id());
}

TEST(DecoderTest, EnforcesMaxEventBytes) {
  Batch exact;
  decode_text("data: 12345\n\n", exact, 5);
  ASSERT_TRUE(exact.ok);
  ASSERT_EQ(exact.events.len(), 1u);
  expect_event(exact.events[0], "12345", "message");

  Batch over;
  decode_text("data: 123456\n\n", over, 5);
  EXPECT_FALSE(over.ok);
  EXPECT_EQ(over.events.len(), 0u);
  EXPECT_EQ(over.error.kind(), http::Error::Kind::Protocol);

  Decoder failed(5);
  Batch   failed_batch;
  feed_text(failed, "data: 123456", failed_batch);
  EXPECT_FALSE(failed_batch.ok);
  EXPECT_TRUE(failed.push('\n').is_err());

  Batch multiline_exact;
  decode_text("data: a\ndata: b\n\n", multiline_exact, 3);
  ASSERT_TRUE(multiline_exact.ok);
  ASSERT_EQ(multiline_exact.events.len(), 1u);
  expect_event(multiline_exact.events[0], "a\nb", "message");

  Batch multiline_over;
  decode_text("data: a\ndata: b\n\n", multiline_over, 2);
  EXPECT_FALSE(multiline_over.ok);
  EXPECT_EQ(multiline_over.error.kind(), http::Error::Kind::Protocol);

  Batch composite_exact;
  decode_text("event: x\ndata: 1234\n\n", composite_exact, 5);
  ASSERT_TRUE(composite_exact.ok);
  ASSERT_EQ(composite_exact.events.len(), 1u);
  expect_event(composite_exact.events[0], "1234", "x");

  Batch composite_over;
  decode_text("event: x\ndata: 1234\n\n", composite_over, 4);
  EXPECT_FALSE(composite_over.ok);
  EXPECT_EQ(composite_over.error.kind(), http::Error::Kind::Protocol);

  Batch zero_limit;
  decode_text(":ignored\ndata:\n\n", zero_limit, 0);
  ASSERT_TRUE(zero_limit.ok);
  ASSERT_EQ(zero_limit.events.len(), 1u);
  expect_event(zero_limit.events[0], "", "message");
}

TEST(EncoderTest, EncodesCompleteFrameAndRoundTrips) {
  Event event;
  event.data     = String::from_utf8("line1\nline2").unwrap();
  event.event    = String::from_utf8("update").unwrap();
  event.id       = Option<String>(String::from_utf8("42").unwrap());
  event.retry_ms = Option<uint64_t>(1500);

  auto encoded = encode(event);
  ASSERT_TRUE(encoded.is_ok());
  const Bytes bytes    = encoded.unwrap();
  const char *expected = "id: 42\nevent: update\nretry: 1500\ndata: line1\ndata: line2\n\n";
  EXPECT_EQ(bytes, Bytes::from(expected));

  Batch decoded;
  decode_bytes(bytes.data(), bytes.size(), decoded);
  ASSERT_TRUE(decoded.ok);
  ASSERT_EQ(decoded.events.len(), 1u);
  expect_event(decoded.events[0], "line1\nline2", "update");
  ASSERT_TRUE(decoded.events[0].id.is_some());
  EXPECT_EQ(decoded.events[0].id.unwrap(), "42");
  ASSERT_TRUE(decoded.events[0].retry_ms.is_some());
  EXPECT_EQ(decoded.events[0].retry_ms.unwrap(), 1500u);
}

TEST(EncoderTest, OmitsDefaultsAndWritesExplicitIdReset) {
  Event defaults;
  auto  encoded = encode(defaults);
  ASSERT_TRUE(encoded.is_ok());
  EXPECT_EQ(encoded.unwrap(), Bytes::from("data: \n\n"));

  Batch decoded;
  decode_bytes(encoded.unwrap().data(), encoded.unwrap().size(), decoded);
  ASSERT_TRUE(decoded.ok);
  ASSERT_EQ(decoded.events.len(), 1u);
  expect_event(decoded.events[0], "", "message");
  EXPECT_TRUE(decoded.events[0].id.is_none());
  EXPECT_TRUE(decoded.events[0].retry_ms.is_none());

  Event reset;
  reset.data         = String::from_utf8("x").unwrap();
  reset.id           = Option<String>(String::from_utf8("").unwrap());
  auto reset_encoded = encode(reset);
  ASSERT_TRUE(reset_encoded.is_ok());
  EXPECT_EQ(reset_encoded.unwrap(), Bytes::from("id: \ndata: x\n\n"));

  Batch reset_decoded;
  decode_bytes(reset_encoded.unwrap().data(), reset_encoded.unwrap().size(), reset_decoded);
  ASSERT_TRUE(reset_decoded.ok);
  ASSERT_EQ(reset_decoded.events.len(), 1u);
  ASSERT_TRUE(reset_decoded.events[0].id.is_some());
  EXPECT_EQ(reset_decoded.events[0].id.unwrap(), "");
  EXPECT_TRUE(reset_decoded.has_last_event_id);
  EXPECT_EQ(reset_decoded.last_event_id, "");
}

TEST(EncoderTest, SplitsDataLinesWithoutFieldInjection) {
  Event event;
  event.data   = String::from_utf8("first\nevent: injected\nid: injected\n\ndata: fake").unwrap();
  auto encoded = encode(event);
  ASSERT_TRUE(encoded.is_ok());
  const char *expected = "data: first\ndata: event: injected\ndata: id: injected\ndata: \n"
                         "data: data: fake\n\n";
  EXPECT_EQ(encoded.unwrap(), Bytes::from(expected));

  Batch decoded;
  decode_bytes(encoded.unwrap().data(), encoded.unwrap().size(), decoded);
  ASSERT_TRUE(decoded.ok);
  ASSERT_EQ(decoded.events.len(), 1u);
  expect_event(decoded.events[0], "first\nevent: injected\nid: injected\n\ndata: fake", "message");
  EXPECT_TRUE(decoded.events[0].id.is_none());

  Event crlf;
  crlf.data         = String::from_utf8("a\rb\r\nc").unwrap();
  auto crlf_encoded = encode(crlf);
  ASSERT_TRUE(crlf_encoded.is_ok());
  EXPECT_EQ(crlf_encoded.unwrap(), Bytes::from("data: a\ndata: b\ndata: c\n\n"));

  Batch crlf_decoded;
  decode_bytes(crlf_encoded.unwrap().data(), crlf_encoded.unwrap().size(), crlf_decoded);
  ASSERT_TRUE(crlf_decoded.ok);
  ASSERT_EQ(crlf_decoded.events.len(), 1u);
  expect_event(crlf_decoded.events[0], "a\nb\nc", "message");
}

TEST(EncoderTest, HonorsExactWireLimitWithEmptyLinesAndUtf8) {
  Event event;
  event.event    = String::from_utf8("note").unwrap();
  event.id       = String::from_utf8("42").unwrap();
  event.retry_ms = 7;
  event.data     = String::from_utf8("\r\n雪\r\r\n\n").unwrap();
  const auto expected =
    Bytes::from("id: 42\nevent: note\nretry: 7\ndata: \ndata: 雪\ndata: \ndata: \ndata: \n\n");
  auto exact = encode(event, expected.size());
  ASSERT_TRUE(exact);
  EXPECT_EQ(exact.unwrap(), expected);
  auto too_small = encode(event, expected.size() - 1);
  ASSERT_FALSE(too_small);
  EXPECT_TRUE(too_small.unwrap_err().is_body());
}

TEST(EncoderTest, RejectsLineBreaksAndNulInMetadata) {
  Event bad_event;
  bad_event.data  = String::from_utf8("x").unwrap();
  bad_event.event = String::from_utf8("bad\nevent").unwrap();
  auto event_err  = encode(bad_event);
  ASSERT_TRUE(event_err.is_err());
  EXPECT_EQ(event_err.unwrap_err().kind(), http::Error::Kind::Protocol);

  bad_event.event = String::from_utf8("bad\revent").unwrap();
  event_err       = encode(bad_event);
  ASSERT_TRUE(event_err.is_err());
  EXPECT_EQ(event_err.unwrap_err().kind(), http::Error::Kind::Protocol);

  Event bad_id;
  bad_id.data = String::from_utf8("x").unwrap();
  bad_id.id   = Option<String>(String::from_utf8("bad\nid").unwrap());
  auto id_err = encode(bad_id);
  ASSERT_TRUE(id_err.is_err());
  EXPECT_EQ(id_err.unwrap_err().kind(), http::Error::Kind::Protocol);

  bad_id.id = Option<String>(String::from_utf8("bad\rid").unwrap());
  id_err    = encode(bad_id);
  ASSERT_TRUE(id_err.is_err());
  EXPECT_EQ(id_err.unwrap_err().kind(), http::Error::Kind::Protocol);

  const char raw_id[]    = {'b', 'a', 'd', '\0'};
  String     id_with_nul = String::from_utf8(raw_id, sizeof(raw_id)).unwrap();
  bad_id.id              = Option<String>(std::move(id_with_nul));
  id_err                 = encode(bad_id);
  ASSERT_TRUE(id_err.is_err());
  EXPECT_EQ(id_err.unwrap_err().kind(), http::Error::Kind::Protocol);
}

TEST(EncoderTest, WritesZeroAndMaximumRetry) {
  Event zero;
  zero.data         = String::from_utf8("x").unwrap();
  zero.retry_ms     = Option<uint64_t>(0);
  auto zero_encoded = encode(zero);
  ASSERT_TRUE(zero_encoded.is_ok());
  EXPECT_EQ(zero_encoded.unwrap(), Bytes::from("retry: 0\ndata: x\n\n"));

  Event maximum;
  maximum.data     = String::from_utf8("x").unwrap();
  maximum.retry_ms = Option<uint64_t>((std::numeric_limits<uint64_t>::max)());
  auto max_encoded = encode(maximum);
  ASSERT_TRUE(max_encoded.is_ok());
  EXPECT_EQ(max_encoded.unwrap(), Bytes::from("retry: 18446744073709551615\ndata: x\n\n"));
}

} // namespace
} // namespace sse
} // namespace xpp
