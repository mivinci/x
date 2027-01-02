/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bt/webtorrent.h>
#include <xpp/rtc/signal.h>
#include <xpp/string.h>

#include <x/json/json.h>

namespace {

xJson *parse(const xpp::String &message) {
  auto bytes = message.as_bytes();
  return xJsonParse(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

} // namespace

TEST(WebTorrent, BinaryTrackerIdsRoundTripAllOctets) {
  xpp::bt::_::WebId expected = {}, actual = {};
  for (size_t start = 0; start < 256; start += sizeof(expected.bytes)) {
    for (size_t i = 0; i < sizeof(expected.bytes); ++i)
      expected.bytes[i] = static_cast<uint8_t>(start + i);
    xpp::String encoded;
    xpp::bt::_::append_web_id(encoded, expected.bytes);
    auto *id = parse(encoded);
    ASSERT_NE(id, nullptr);
    EXPECT_TRUE(xpp::bt::_::web_id(id, actual));
    EXPECT_EQ(actual, expected);
    xJsonFree(id);
  }
  const char *invalid[] = {"\"short\"", "\"01234567890123456789A\"",
                           "\"0123456789012345678\\u0100\""};
  for (auto *text : invalid) {
    auto *id = xJsonParse(text, std::strlen(text));
    ASSERT_NE(id, nullptr);
    EXPECT_FALSE(xpp::bt::_::web_id(id, actual));
    xJsonFree(id);
  }
}

TEST(WebTorrent, EscapedSdpOutlivesTheLocalSignal) {
  const char text[] = "v=0\r\na=example:\"one\\two\"\r\n";
  for (bool offer : {true, false}) {
    auto sdp = xpp::String::from_utf8(text);
    ASSERT_TRUE(sdp);
    auto encoded = xpp::bt::_::description(offer ? xpp::rtc::Signal::offer(std::move(*sdp))
                                                 : xpp::rtc::Signal::answer(std::move(*sdp)),
                                           offer);
    auto *json = parse(encoded);
    ASSERT_NE(json, nullptr);
    EXPECT_TRUE(xpp::bt::_::web_text(xJsonObjectGet(json, "type"), offer ? "offer" : "answer"));
    EXPECT_TRUE(xpp::bt::_::web_text(xJsonObjectGet(json, "sdp"), text));
    xJsonFree(json);
  }
}
