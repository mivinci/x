/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sdp_private.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

const char kSession[] = "v=0\r\no=- 92233720368547758 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                        "a=group:BUNDLE 0\r\na=extmap-allow-mixed\r\na=msid-semantic: WMS\r\n";
const char kMedia[] =
  "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n";
const char kFingerprint[] = "a=fingerprint:sha-256 00:01:02:03:04:05:06:07:08:09:0a:0B:0c:0D:0E:0F:"
                            "10:11:12:13:14:15:16:17:18:19:1A:1B:1C:1D:1E:1F\r\n";
const char kIce[]         = "a=ice-ufrag:ab+/\r\na=ice-pwd:0123456789abcdefABCDEF+/\r\n";
const char kOffer[]       = "a=setup:actpass\r\na=sctp-port:5000\r\n";
const char kHost[] =
  "a=candidate:42 1 udp 2122260223 192.0.2.18 55809 typ host generation 0 ufrag ab+/ "
  "network-id 3 network-cost 0\r\n";
const char kMdns[] =
  "a=candidate:1 1 UDP 2122260223 d367b135-98ff-4a42-bb50-6cabd27d23b1.local 58900 typ host "
  "generation 0 ufrag ab+/ network-cost 999\r\n";
const char kTcp[] =
  "a=candidate:2 1 tcp 1518280447 192.0.2.1 9 typ host tcptype active generation 0\r\n";

struct Description {
  xRtcSdpDescription value = {};
  Description()            = default;
  ~Description() {
    xRtcSdpDestroy(&value);
  }
  Description(const Description &)            = delete;
  Description &operator=(const Description &) = delete;

  xErrno parse(const std::string &sdp, xRtcSdpType type = xRtcSdpType_Offer) {
    xRtcSdpDestroy(&value);
    return xRtcSdpParse(sdp.data(), sdp.size(), type, &value);
  }
};

xRtcSdpConfig config(xRtcSdpType type, xRtcSdpSetup setup) {
  xRtcSdpConfig cfg = {};
  cfg.type          = type;
  cfg.setup         = setup;
  std::strcpy(cfg.mid, "data");
  std::strcpy(cfg.ice_ufrag, "ab+/");
  std::strcpy(cfg.ice_pwd, "0123456789abcdefABCDEF+/");
  for (size_t i = 0; i < XRTC_SDP_FINGERPRINT_SIZE; ++i)
    cfg.fingerprint.digest[i] = static_cast<uint8_t>(i);
  return cfg;
}

std::string render(const xRtcSdpConfig &cfg) {
  xRtcSdpText text = {};
  EXPECT_EQ(xErrno_Ok, xRtcSdpRender(&cfg, &text));
  if (!text.data) return {};
  EXPECT_EQ(text.size, std::strlen(text.data));
  std::string sdp(text.data, text.size);
  xRtcSdpTextRelease(&text);
  EXPECT_EQ(nullptr, text.data);
  EXPECT_EQ(0u, text.size);
  return sdp;
}

xErrno parse_candidate(const std::string &line, xRtcSdpCandidate &candidate) {
  return xRtcSdpParseCandidate(line.data(), line.size(), &candidate);
}

TEST(RtcSdp, OfferAnswerRoundTripPreservesDirectionalLimitsAndRoles) {
  xRtcSdpCandidate candidates[2] = {};
  ASSERT_EQ(xErrno_Ok, parse_candidate(kHost, candidates[0]));
  ASSERT_EQ(xErrno_Ok, parse_candidate("candidate:b+/ 1 UDP 100 2001:db8::9 65535 typ relay "
                                       "raddr :: rport 9 generation 1 network-cost 50",
                                       candidates[1]));
  auto offer              = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
  offer.candidates        = candidates;
  offer.candidate_count   = 2;
  offer.sctp_port         = 6321;
  offer.trickle           = true;
  offer.end_of_candidates = true;
  offer.max_message_size  = 262144;
  std::strcpy(offer.tls_id, "rtcABCDEFGHIJKLMNOpqrs0123456");
  auto text = render(offer);
  EXPECT_LT(text.find("a=candidate:42"), text.find("a=candidate:b+/"));
  EXPECT_LT(text.find("a=candidate:b+/"), text.find("a=end-of-candidates\r\n"));
  EXPECT_NE(std::string::npos, text.find("a=tls-id:rtcABCDEFGHIJKLMNOpqrs0123456\r\n"));
  Description parsed;
  ASSERT_EQ(xErrno_Ok, parsed.parse(text));
  text.assign(text.size(), '?');
  auto &local = parsed.value;
  EXPECT_EQ(xRtcSdpType_Offer, local.type);
  EXPECT_EQ(xRtcSdpSetup_Actpass, local.setup);
  EXPECT_TRUE(local.trickle);
  EXPECT_TRUE(local.end_of_candidates);
  EXPECT_TRUE(local.has_max_message_size);
  EXPECT_EQ(262144u, local.max_message_size);
  EXPECT_EQ(6321, local.sctp_port);
  EXPECT_STREQ(offer.tls_id, local.tls_id);
  EXPECT_STREQ(offer.mid, local.mid);
  EXPECT_STREQ(offer.ice_ufrag, local.ice_ufrag);
  EXPECT_STREQ(offer.ice_pwd, local.ice_pwd);
  EXPECT_EQ(
    0, std::memcmp(offer.fingerprint.digest, local.fingerprint.digest, XRTC_SDP_FINGERPRINT_SIZE));
  ASSERT_EQ(2u, local.candidate_count);
  EXPECT_STREQ("42", local.candidates[0].candidate.foundation);
  EXPECT_STREQ("ab+/", local.candidates[0].ufrag);
  EXPECT_TRUE(local.candidates[0].has_generation);
  EXPECT_EQ(0u, local.candidates[0].generation);
  EXPECT_TRUE(local.candidates[0].has_network_cost);
  EXPECT_EQ(0u, local.candidates[0].network_cost);
  EXPECT_EQ(xRtcIceCandidateType_Relay, local.candidates[1].candidate.type);
  EXPECT_EQ(6, local.candidates[1].candidate.related.family);
  EXPECT_EQ(9, local.candidates[1].candidate.related.port);
  EXPECT_EQ(50u, local.candidates[1].network_cost);
  EXPECT_EQ(1u, local.candidates[1].generation);

  for (xRtcSdpSetup setup : {xRtcSdpSetup_Active, xRtcSdpSetup_Passive}) {
    auto answer = config(xRtcSdpType_Answer, setup);
    std::strcpy(answer.ice_ufrag, "peer");
    auto wire = render(answer);
    EXPECT_EQ(std::string::npos, wire.find("a=tls-id:"));
    EXPECT_EQ(std::string::npos, wire.find("a=max-message-size:"));
    Description remote;
    ASSERT_EQ(xErrno_Ok, remote.parse(wire, xRtcSdpType_Answer));
    EXPECT_STREQ(local.mid, remote.value.mid);
    EXPECT_STREQ("", remote.value.tls_id);
    EXPECT_FALSE(remote.value.trickle);
    EXPECT_FALSE(remote.value.end_of_candidates);
    EXPECT_FALSE(remote.value.has_max_message_size);
    EXPECT_EQ(65536u, remote.value.max_message_size);
    EXPECT_EQ(5000, remote.value.sctp_port);
    xRtcSdpDtlsRole a, b;
    ASSERT_EQ(xErrno_Ok, xRtcSdpResolveRole(local.setup, remote.value.setup, &a));
    ASSERT_EQ(xErrno_Ok, xRtcSdpResolveRole(remote.value.setup, local.setup, &b));
    EXPECT_EQ(setup == xRtcSdpSetup_Active ? xRtcSdpDtlsRole_Server : xRtcSdpDtlsRole_Client, a);
    EXPECT_EQ(setup == xRtcSdpSetup_Active ? xRtcSdpDtlsRole_Client : xRtcSdpDtlsRole_Server, b);
  }
}

TEST(RtcSdp, BrowserOfferSkipsOnlyUnsupportedCandidates) {
  auto sdp = std::string(kSession) + kMedia + kMdns + kHost + kTcp +
             "a=candidate:3 2 udp 1 192.0.2.1 12345 typ host\r\n"
             "a=candidate:4 1 udp 100 198.51.100.4 44123 typ srflx raddr 0.0.0.0 rport 0 "
             "generation 0 network-id 7 ufrag ab+/ network-cost 999\r\n"
             "a=candidate:5 1 udp 2113937151 2001:db8:12::345 54554 typ host\r\n"
             "a=end-of-candidates\r\n" +
             kIce + "a=ice-options:renomination trickle\r\n" + kFingerprint +
             "a=setup:actpass\r\na=sctp-port:5000\r\na=max-message-size:262144\r\n";
  Description parsed;
  ASSERT_EQ(xErrno_Ok, parsed.parse(sdp));
  auto &desc = parsed.value;
  EXPECT_STREQ("0", desc.mid);
  EXPECT_STREQ("ab+/", desc.ice_ufrag);
  EXPECT_STREQ("", desc.tls_id);
  EXPECT_EQ(262144u, desc.max_message_size);
  EXPECT_TRUE(desc.trickle);
  EXPECT_TRUE(desc.end_of_candidates);
  ASSERT_EQ(3u, desc.candidate_count);
  EXPECT_STREQ("42", desc.candidates[0].candidate.foundation);
  EXPECT_EQ(55809, desc.candidates[0].candidate.address.port);
  EXPECT_EQ(2122260223u, desc.candidates[0].candidate.priority);
  EXPECT_EQ(xRtcIceCandidateType_ServerReflexive, desc.candidates[1].candidate.type);
  EXPECT_EQ(4, desc.candidates[1].candidate.related.family);
  EXPECT_EQ(0, desc.candidates[1].candidate.related.port);
  EXPECT_EQ(6, desc.candidates[2].candidate.address.family);
  EXPECT_EQ(0x45, desc.candidates[2].candidate.address.ip[15]);
  EXPECT_STREQ("", desc.candidates[2].ufrag);
  xRtcSdpCandidate ignored;
  EXPECT_EQ(xErrno_NotSupported, parse_candidate(kMdns, ignored));
  EXPECT_EQ(xErrno_NotSupported, parse_candidate(kTcp, ignored));
  EXPECT_EQ(xErrno_NotSupported, parse_candidate("1 1 UDP 100 203.0.113.1 42 typ future", ignored));
  auto trickle_only = std::string(kSession) + kMedia + kIce + kFingerprint + kOffer +
                      "a=ice-options:trickle\r\n" + kMdns + kTcp;
  ASSERT_EQ(xErrno_Ok, parsed.parse(trickle_only));
  EXPECT_TRUE(desc.trickle);
  EXPECT_EQ(0u, desc.candidate_count);
  EXPECT_EQ(nullptr, desc.candidates);
  EXPECT_FALSE(desc.end_of_candidates);
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(sdp + "a=candidate:1 1 udp 10 300.0.0.1 5 typ host\n"));
  EXPECT_EQ(0u, desc.candidate_count);
  EXPECT_EQ(nullptr, desc.candidates);
}

TEST(RtcSdp, BrowserAnswerInheritsSessionAttributesAndOverridesIce) {
  const std::string session = std::string(kSession) + kIce + kFingerprint +
                              "a=ice-options:trickle\n"
                              "a=tls-id:00000000000000000000\n"
                              "a=setup:active\n"
                              "a=unknown-session:some text\n";
  auto answer = session + kMedia +
                "a=ice-ufrag:other\n"
                "a=ice-pwd:1234567890123456789012\n"
                "a=sendrecv\nb=AS:30\n"
                "a=sctp-port:65535\n"
                "a=max-message-size:0\n"
                "a=end-of-candidates";
  Description parsed;
  ASSERT_EQ(xErrno_Ok, parsed.parse(answer, xRtcSdpType_Answer));
  auto &desc = parsed.value;
  EXPECT_STREQ("other", desc.ice_ufrag);
  EXPECT_STREQ("1234567890123456789012", desc.ice_pwd);
  EXPECT_STREQ("00000000000000000000", desc.tls_id);
  EXPECT_EQ(xRtcSdpSetup_Active, desc.setup);
  EXPECT_EQ(65535, desc.sctp_port);
  EXPECT_TRUE(desc.trickle);
  EXPECT_TRUE(desc.end_of_candidates);
  EXPECT_TRUE(desc.has_max_message_size);
  EXPECT_EQ(0u, desc.max_message_size);
  for (size_t i = 0; i < XRTC_SDP_FINGERPRINT_SIZE; ++i)
    EXPECT_EQ(i, desc.fingerprint.digest[i]);
  auto overrides = session + kMedia +
                   "a=sctp-port:5000\n"
                   "a=setup:passive\na=tls-id:11111111111111111111\n" +
                   kFingerprint;
  ASSERT_EQ(xErrno_Ok, parsed.parse(overrides, xRtcSdpType_Answer));
  EXPECT_EQ(xRtcSdpSetup_Passive, desc.setup);
  EXPECT_STREQ("11111111111111111111", desc.tls_id);
  EXPECT_STREQ("ab+/", desc.ice_ufrag);
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(answer + "\na=ice-ufrag:twice", xRtcSdpType_Answer));
}

TEST(RtcSdp, ExplicitZeroAndMaximumMessageSizeAreDistinctFromOmission) {
  auto answer                 = config(xRtcSdpType_Answer, xRtcSdpSetup_Active);
  answer.has_max_message_size = true;
  for (uint32_t limit : {0u, 1u, 65536u, UINT32_MAX}) {
    answer.max_message_size = limit;
    auto text               = render(answer);
    EXPECT_NE(std::string::npos, text.find("a=max-message-size:" + std::to_string(limit) + "\r\n"));
    Description parsed;
    ASSERT_EQ(xErrno_Ok, parsed.parse(text, xRtcSdpType_Answer));
    EXPECT_TRUE(parsed.value.has_max_message_size);
    EXPECT_EQ(limit, parsed.value.max_message_size);
  }
}

TEST(RtcSdp, TrickleCandidateRenderingHonorsCallerStorage) {
  xRtcSdpCandidate candidate;
  ASSERT_EQ(xErrno_Ok, parse_candidate(" \tcandidate:f+/ 1 uDp 300 203.0.113.8 80 typ prflx "
                                       "rport 999 raddr 192.0.2.3 ufrag ab+/ generation 0 "
                                       "network-cost 0 x-foo bar \r\n",
                                       candidate));
  const std::string expected =
    "a=candidate:f+/ 1 UDP 300 203.0.113.8 80 typ prflx "
    "raddr 192.0.2.3 rport 999 ufrag ab+/ generation 0 network-cost 0\r\n";
  size_t needed = 0;
  ASSERT_EQ(xErrno_Busy, xRtcSdpRenderCandidate(&candidate, nullptr, 0, &needed));
  ASSERT_EQ(expected.size(), needed);
  std::vector<char> buffer(needed + 1, '#');
  EXPECT_EQ(xErrno_Busy, xRtcSdpRenderCandidate(&candidate, buffer.data(), needed, &needed));
  EXPECT_EQ(std::vector<char>(expected.size() + 1, '#'), buffer);
  ASSERT_EQ(xErrno_Ok, xRtcSdpRenderCandidate(&candidate, buffer.data(), buffer.size(), &needed));
  EXPECT_EQ(expected, buffer.data());
  EXPECT_EQ('\0', buffer.back());
  candidate.component = 2;
  EXPECT_EQ(xErrno_InvalidArg,
            xRtcSdpRenderCandidate(&candidate, buffer.data(), buffer.size(), &needed));
  EXPECT_EQ(expected, buffer.data());
}

TEST(RtcSdp, PortExtensionsAreBoundToOneObservedIpv4Mapping) {
  const std::string base =
    "a=candidate:p 1 UDP 100 198.51.100.4 41000 typ srflx raddr 192.0.2.3 rport 4000";
  const auto       line = base + " xpp-predicted 41002,41004\r\n";
  xRtcSdpCandidate candidate;
  ASSERT_EQ(xErrno_Ok, parse_candidate(line, candidate));
  EXPECT_EQ(xRtcIceCandidateType_ServerReflexive, candidate.candidate.type);
  EXPECT_EQ(41000u, candidate.candidate.address.port);
  EXPECT_EQ(4000u, candidate.candidate.related.port);
  ASSERT_EQ(2u, candidate.ports.predicted_count);
  EXPECT_EQ(41004u, candidate.ports.predicted[1]);
  auto offer            = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
  offer.candidates      = &candidate;
  offer.candidate_count = 1;
  EXPECT_NE(std::string::npos, render(offer).find(line));

  // Legacy extensions must not add targets or hide predictions on the same line.
  ASSERT_EQ(xErrno_Ok, parse_candidate(base + " xpp-random 49152,65535", candidate));
  EXPECT_FALSE(sdpHasPortHints(&candidate));
  ASSERT_EQ(xErrno_Ok,
            parse_candidate(base + " xpp-random 49152 xpp-predicted 41002,41004", candidate));
  EXPECT_NE(std::string::npos, render(offer).find(line));
  EXPECT_EQ(std::string::npos, render(offer).find("xpp-random"));

  for (const auto *bad :
       {" xpp-predicted 41000", " xpp-predicted 41001,", " xpp-predicted 41002 xpp-predicted 41003",
        " xpp-predicted 41001,,41003", " xpp-predicted 42000",
        " xpp-predicted 41001,41002,41003,41004,41005,41006,41007,41008,41009,"
        "41010,41011"}) {
    EXPECT_EQ(xErrno_InvalidArg, parse_candidate(base + bad, candidate)) << bad;
    EXPECT_FALSE(sdpHasPortHints(&candidate));
  }
  EXPECT_EQ(xErrno_InvalidArg,
            parse_candidate("p 1 UDP 100 192.0.2.1 41000 typ host xpp-predicted 41001", candidate));
  EXPECT_EQ(xErrno_InvalidArg, parse_candidate("p 1 UDP 100 2001:db8::1 41000 typ srflx "
                                               "raddr :: rport 9 xpp-predicted 41001",
                                               candidate));
}

TEST(RtcSdp, BirthdayOffersCarryOneObservationAndBoundedProposals) {
  const std::string base = "a=candidate:c 1 UDP 100 198.51.100.4 51000 typ srflx "
                           "raddr 192.0.2.3 rport 4000 ufrag ab+/ ";
  xRtcSdpCandidate  parsed;
  for (const auto *extension : {"xpp-birthday stable/32", "xpp-birthday varies/50000,65535",
                                "xpp-predicted 51001 xpp-birthday varies/1024,65535"}) {
    auto line = base + extension + "\r\n";
    ASSERT_EQ(xErrno_Ok, parse_candidate(line, parsed));
    EXPECT_EQ(51000u, parsed.ports.birthday.address.port);
    EXPECT_EQ(parsed.ports.birthday.varies ? 2u : 32u, parsed.ports.birthday.count);
    auto offer            = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
    offer.candidates      = &parsed;
    offer.candidate_count = 1;
    EXPECT_NE(std::string::npos, render(offer).find(line));
  }
  for (const auto *bad : {"stable/0", "stable/33", "varies/0", "varies/1023", "varies/51000",
                          "varies/65536", "varies/50000,50000", "varies/", "varies/50000,",
                          "unknown/3", "stable/1 xpp-birthday varies/50000"}) {
    EXPECT_EQ(xErrno_InvalidArg, parse_candidate(base + "xpp-birthday " + bad, parsed)) << bad;
    EXPECT_FALSE(sdpHasPortHints(&parsed));
  }
  EXPECT_EQ(xErrno_InvalidArg, parse_candidate("a 1 UDP 1 192.0.2.1 5000 typ host "
                                               "xpp-birthday stable/1",
                                               parsed));
  EXPECT_EQ(xErrno_InvalidArg, parse_candidate("a 1 UDP 1 2001:db8::1 5000 typ srflx "
                                               "raddr :: rport 9 xpp-birthday stable/1",
                                               parsed));
}

TEST(RtcSdp, ExtendedBirthdayLimitRequiresAFullInlineOfferAndFitsOneCandidate) {
  const std::string base   = "a=candidate:c 1 UDP 100 198.51.100.4 51000 typ srflx "
                             "raddr 192.0.2.3 rport 4000 ufrag ab+/ ";
  std::string       varies = "xpp-birthday varies/";
  for (unsigned i = 0; i < XRTC_ICE_BIRTHDAY_INLINE_MAX; ++i) {
    if (i) varies += ",";
    varies += std::to_string(50000 + i);
  }
  const std::string stable = "xpp-birthday stable/32";
  xRtcSdpCandidate  parsed;
  for (const auto &proposal : {stable, varies}) {
    for (unsigned limit : {33u, 255u, 256u, 512u}) {
      auto extension = "xpp-birthday-limit " + std::to_string(limit);
      ASSERT_EQ(xErrno_Ok, parse_candidate(base + extension + " " + proposal, parsed));
      EXPECT_EQ(limit, parsed.ports.birthday.extended_limit);
      EXPECT_EQ(32u, parsed.ports.birthday.count);
      char   line[XRTC_SDP_CANDIDATE_MAX_SIZE + 1];
      size_t size;
      ASSERT_EQ(xErrno_Ok, xRtcSdpRenderCandidate(&parsed, line, sizeof(line), &size));
      EXPECT_EQ(base + proposal + " " + extension + "\r\n", std::string(line, size));
    }
    for (const auto *invalid : {"0", "32", "513", "65537", "512 xpp-birthday-limit 512"})
      EXPECT_EQ(xErrno_InvalidArg,
                parse_candidate(base + proposal + " xpp-birthday-limit " + invalid, parsed));
  }
  EXPECT_EQ(xErrno_InvalidArg, parse_candidate(base + "xpp-birthday-limit 512", parsed));
  EXPECT_EQ(xErrno_InvalidArg,
            parse_candidate(base + "xpp-birthday stable/1 xpp-birthday-limit 512", parsed));
  EXPECT_EQ(xErrno_InvalidArg, parse_candidate(base + varies + ",50032", parsed));
}

TEST(RtcSdp, NumericAddressesRoundTripIncludingCompressionAndScope) {
  for (const char *address :
       {"127.0.0.1", "192.0.2.255", "2001:db8::", "::1", "1:2:3:4:5:6:7:8", "2001:0:0:1:0:0:2:3",
        "fe80::1%42", "2001:db8:abcd:ff00:1:2::9", "::ffff:192.0.2.128"}) {
    SCOPED_TRACE(address);
    auto             input = std::string("a 1 UDP 123 ") + address + " 1234 typ host";
    xRtcSdpCandidate value, decoded;
    ASSERT_EQ(xErrno_Ok, parse_candidate(input, value));
    char   output[XRTC_SDP_CANDIDATE_MAX_SIZE + 1];
    size_t size;
    ASSERT_EQ(xErrno_Ok, xRtcSdpRenderCandidate(&value, output, sizeof(output), &size));
    ASSERT_EQ(xErrno_Ok, xRtcSdpParseCandidate(output, size, &decoded));
    auto &a = value.candidate.address;
    auto &b = decoded.candidate.address;
    EXPECT_EQ(std::strchr(address, ':') ? 6 : 4, a.family);
    EXPECT_EQ(a.family, b.family);
    EXPECT_EQ(0, std::memcmp(a.ip, b.ip, sizeof(a.ip)));
    EXPECT_EQ(1234, b.port);
    EXPECT_EQ(std::strchr(address, '%') ? 42u : 0u, b.scope);
    if (!std::strcmp(address, "::ffff:192.0.2.128")) {
      EXPECT_EQ(0xff, b.ip[10]);
      EXPECT_EQ(0xff, b.ip[11]);
      EXPECT_EQ(192, b.ip[12]);
      EXPECT_EQ(128, b.ip[15]);
    }
  }
  for (const char *address :
       {"0.0.0.0", "224.0.0.1", "127.0.0", "127.0.0.01", "127.0.0.256", "192.0.2.3%1",
        "::", "1:", "ff02::1", "2001:db8:1:2:3:4:5:6:", "1::2::3", ":::2", "1:2:3:4:5:6:7:8:9",
        "1:2:3:4:5:6:7::8", "1:2:3:4:5:6:7:10.0.0.1", "::ffff:300.0.0.1", "fe80::1%abc"}) {
    SCOPED_TRACE(address);
    xRtcSdpCandidate value;
    auto             line = std::string("a 1 UDP 123 ") + address + " 1234 typ host";
    EXPECT_EQ(xErrno_InvalidArg, parse_candidate(line, value));
  }
}

TEST(RtcSdp, MalformedCandidatesAndDuplicateExtensionsAreRejected) {
  for (const char *line :
       {"1 1 UDP 1 192.0.2.1 65536 typ host", "1 1 UDP 2147483648 192.0.2.1 80 typ host",
        "1 1 UDP 0 192.0.2.1 80 typ host", "1 1 UDP 1 192.0.2.1 80 typ srflx raddr 192.0.2.2",
        "1 1 UDP 1 192.0.2.1 80 typ host ufrag abcd ufrag efgh",
        "1 1 UDP 1 192.0.2.1 80 typ host generation 0 generation 1",
        "1 1 UDP 1 192.0.2.1 80 typ host network-cost 4294967296",
        "1 1 UDP 1 192.0.2.1 80 typ host unknown", "1 1 TCP 1 192.0.2.1 80 typ host tcptype",
        "1 1 UDP 1 192.0.2.1 80 typ host\r\na=ice-ufrag:aaaa"}) {
    SCOPED_TRACE(line);
    xRtcSdpCandidate value;
    EXPECT_EQ(xErrno_InvalidArg, parse_candidate(line, value));
    EXPECT_EQ(0, value.component);
  }
}

TEST(RtcSdp, NegotiationRejectsConflictingRolesAndUnsupportedMedia) {
  xRtcSdpDtlsRole role;
  EXPECT_EQ(xErrno_Ok, xRtcSdpResolveRole(xRtcSdpSetup_Actpass, xRtcSdpSetup_Actpass, &role));
  EXPECT_EQ(xRtcSdpDtlsRole_Unresolved, role);
  for (xRtcSdpSetup setup : {xRtcSdpSetup_Active, xRtcSdpSetup_Passive}) {
    EXPECT_EQ(xErrno_NotSupported, xRtcSdpResolveRole(setup, setup, &role));
    EXPECT_EQ(xRtcSdpDtlsRole_Unresolved, role);
  }
  EXPECT_EQ(xErrno_Ok, xRtcSdpResolveRole(xRtcSdpSetup_Active, xRtcSdpSetup_Passive, &role));
  EXPECT_EQ(xRtcSdpDtlsRole_Client, role);
  EXPECT_EQ(xErrno_Ok, xRtcSdpResolveRole(xRtcSdpSetup_Passive, xRtcSdpSetup_Active, &role));
  EXPECT_EQ(xRtcSdpDtlsRole_Server, role);
  EXPECT_EQ(xErrno_InvalidArg, xRtcSdpResolveRole(-1, xRtcSdpSetup_Active, &role));

  const std::string base = std::string(kSession) + kMedia + kIce + kFingerprint;
  Description       parsed;
  EXPECT_EQ(xErrno_NotSupported, parsed.parse(base + kOffer, xRtcSdpType_Answer));
  EXPECT_EQ(xErrno_NotSupported, parsed.parse(base + "a=setup:active\na=sctp-port:5000\n"));
  EXPECT_EQ(xErrno_NotSupported, parsed.parse(base + kOffer + kMedia));
  EXPECT_EQ(
    xErrno_NotSupported,
    parsed.parse(std::string(kSession) + "m=application 9 TCP/DTLS/SCTP webrtc-datachannel\r\n"));
  EXPECT_EQ(xErrno_NotSupported,
            parsed.parse(std::string(kSession) + "m=audio 9 UDP/TLS/RTP/SAVPF 111 103 104\r\n"));
  EXPECT_EQ(
    xErrno_NotSupported,
    parsed.parse(std::string(kSession) + "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"));
}

TEST(RtcSdp, InvalidDescriptionsReleasePartiallyParsedState) {
  const std::string base = std::string(kSession) + kMedia + kIce + kHost + kOffer;
  Description       parsed;
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(base));
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(base + "a=fingerprint:sha-256 11:22\r\n"));
  EXPECT_EQ(xErrno_NotSupported, parsed.parse(base + "a=fingerprint:sha-1 11:22\r\n"));
  for (const char *bad :
       {"a=ice-ufrag:abcd", "a=ice-pwd:0123456789abcdefABCDEF+/", "a=tls-id:too-short",
        "a=setup:actpass", "a=mid:again", "a=max-message-size:4294967296", "a=max-message-size:-1",
        "a=max-message-size:18446744073709551616", "a=sctp-port:9",
        "a=max-message-size:1\na=max-message-size:0", kFingerprint}) {
    SCOPED_TRACE(bad);
    EXPECT_EQ(xErrno_InvalidArg, parsed.parse(base + kFingerprint + bad));
    EXPECT_EQ(nullptr, parsed.value.candidates);
    EXPECT_EQ(0u, parsed.value.candidate_count);
  }
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(base + kFingerprint + std::string("a=x\0y", 5)));
  auto state = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
  std::strcpy(state.ice_pwd, "short");
  xRtcSdpText text;
  EXPECT_EQ(xErrno_InvalidArg, xRtcSdpRender(&state, &text));
  EXPECT_EQ(nullptr, text.data);
  state = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
  std::memset(state.tls_id, 'a', sizeof(state.tls_id));
  EXPECT_EQ(xErrno_InvalidArg, xRtcSdpRender(&state, &text));
}

TEST(RtcSdp, BoundsCandidateGrowthAndRenderedLength) {
  xRtcSdpCandidate value;
  ASSERT_EQ(xErrno_Ok, parse_candidate(kHost, value));
  std::vector<xRtcSdpCandidate> candidates(XRTC_SDP_MAX_CANDIDATES, value);
  auto                          cfg = config(xRtcSdpType_Offer, xRtcSdpSetup_Actpass);
  cfg.candidates                    = candidates.data();
  cfg.candidate_count               = candidates.size();
  auto        wire                  = render(cfg);
  Description parsed;
  ASSERT_EQ(xErrno_Ok, parsed.parse(wire));
  EXPECT_EQ(candidates.size(), parsed.value.candidate_count);
  EXPECT_EQ(xErrno_Busy, parsed.parse(wire + kHost));
  EXPECT_EQ(nullptr, parsed.value.candidates);
  for (auto &candidate : candidates) {
    std::memset(candidate.ufrag, 'u', XRTC_ICE_CREDENTIAL_MAX);
    candidate.ufrag[XRTC_ICE_CREDENTIAL_MAX] = 0;
  }
  xRtcSdpText output;
  EXPECT_EQ(xErrno_Busy, xRtcSdpRender(&cfg, &output));
  EXPECT_EQ(nullptr, output.data);
  EXPECT_EQ(xErrno_InvalidArg, parsed.parse(std::string(XRTC_SDP_MAX_SIZE + 1, 'x')));
}

} // namespace
