/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sdp_test.cpp - Unit tests for SDP encoding / decoding
 */

#include "sdp.h"

#include <arpa/inet.h>
#include <string.h>

#include <limits>
#include <string>

#include <gtest/gtest.h>

namespace {

const char *const kSha256Fingerprint = "sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                                       "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99";

void init_host_candidate(xIceCandidate *cand, const char *foundation, const char *ip, uint16_t port,
                         int family = AF_INET) {
  memset(cand, 0, sizeof(*cand));
  strncpy(cand->foundation, foundation, XICE_FOUNDATION_MAX_LEN - 1);
  cand->component_id = 1;
  cand->priority     = 2130706431;
  cand->type         = xIceCandidateType_Host;

  if (family == AF_INET) {
    struct sockaddr_in *addr = reinterpret_cast<struct sockaddr_in *>(&cand->addr);
    addr->sin_family         = AF_INET;
    addr->sin_port           = htons(port);
    inet_pton(AF_INET, ip, &addr->sin_addr);
  } else {
    struct sockaddr_in6 *addr = reinterpret_cast<struct sockaddr_in6 *>(&cand->addr);
    addr->sin6_family         = AF_INET6;
    addr->sin6_port           = htons(port);
    inet_pton(AF_INET6, ip, &addr->sin6_addr);
  }
}

} // namespace

/* ───────────────────── Candidate Line ───────────────────── */

TEST(SdpTest, EncodeCandidateHost) {
  xIceCandidate cand;
  memset(&cand, 0, sizeof(cand));
  strncpy(cand.foundation, "12345", XICE_FOUNDATION_MAX_LEN);
  cand.component_id = 1;
  cand.priority     = 2130706431;
  cand.type         = xIceCandidateType_Host;

  struct sockaddr_in *a4 = reinterpret_cast<struct sockaddr_in *>(&cand.addr);
  a4->sin_family         = AF_INET;
  a4->sin_port           = htons(5000);
  inet_pton(AF_INET, "192.168.1.100", &a4->sin_addr);

  char buf[256];
  int  len = xIceSdpEncodeCandidate(&cand, buf, sizeof(buf));
  ASSERT_GT(len, 0);

  EXPECT_NE(strstr(buf, "a=candidate:12345"), nullptr);
  EXPECT_NE(strstr(buf, "192.168.1.100"), nullptr);
  EXPECT_NE(strstr(buf, "5000"), nullptr);
  EXPECT_NE(strstr(buf, "typ host"), nullptr);
}

TEST(SdpTest, EncodeCandidateSrflx) {
  xIceCandidate cand;
  memset(&cand, 0, sizeof(cand));
  strncpy(cand.foundation, "99999", XICE_FOUNDATION_MAX_LEN);
  cand.component_id = 1;
  cand.priority     = 1694498815;
  cand.type         = xIceCandidateType_Srflx;

  struct sockaddr_in *a4 = reinterpret_cast<struct sockaddr_in *>(&cand.addr);
  a4->sin_family         = AF_INET;
  a4->sin_port           = htons(3000);
  inet_pton(AF_INET, "203.0.113.5", &a4->sin_addr);

  struct sockaddr_in *r4 = reinterpret_cast<struct sockaddr_in *>(&cand.rel_addr);
  r4->sin_family         = AF_INET;
  r4->sin_port           = htons(5000);
  inet_pton(AF_INET, "192.168.1.100", &r4->sin_addr);

  char buf[256];
  int  len = xIceSdpEncodeCandidate(&cand, buf, sizeof(buf));
  ASSERT_GT(len, 0);

  EXPECT_NE(strstr(buf, "typ srflx"), nullptr);
  EXPECT_NE(strstr(buf, "raddr 192.168.1.100"), nullptr);
  EXPECT_NE(strstr(buf, "rport 5000"), nullptr);
}

TEST(SdpTest, DecodeCandidateHost) {
  const char   *line = "a=candidate:12345 1 UDP 2130706431 192.168.1.100 5000 typ host";
  xIceCandidate cand;
  ASSERT_EQ(xIceSdpDecodeCandidate(line, &cand), xErrno_Ok);

  EXPECT_STREQ(cand.foundation, "12345");
  EXPECT_EQ(cand.component_id, 1);
  EXPECT_EQ(cand.priority, 2130706431u);
  EXPECT_EQ(cand.type, xIceCandidateType_Host);

  struct sockaddr_in *a4 = reinterpret_cast<struct sockaddr_in *>(&cand.addr);
  EXPECT_EQ(a4->sin_family, AF_INET);
  EXPECT_EQ(ntohs(a4->sin_port), 5000);

  char ip[32];
  inet_ntop(AF_INET, &a4->sin_addr, ip, sizeof(ip));
  EXPECT_STREQ(ip, "192.168.1.100");
}

TEST(SdpTest, DecodeCandidateSrflx) {
  const char   *line = "a=candidate:99999 1 UDP 1694498815 203.0.113.5 3000 typ "
                       "srflx raddr 192.168.1.100 rport 5000";
  xIceCandidate cand;
  ASSERT_EQ(xIceSdpDecodeCandidate(line, &cand), xErrno_Ok);

  EXPECT_EQ(cand.type, xIceCandidateType_Srflx);

  struct sockaddr_in *r4 = reinterpret_cast<struct sockaddr_in *>(&cand.rel_addr);
  EXPECT_EQ(r4->sin_family, AF_INET);
  EXPECT_EQ(ntohs(r4->sin_port), 5000);

  char ip[32];
  inet_ntop(AF_INET, &r4->sin_addr, ip, sizeof(ip));
  EXPECT_STREQ(ip, "192.168.1.100");
}

TEST(SdpTest, CandidateRoundTrip) {
  xIceCandidate orig;
  memset(&orig, 0, sizeof(orig));
  strncpy(orig.foundation, "42", XICE_FOUNDATION_MAX_LEN);
  orig.component_id = 1;
  orig.priority     = 100;
  orig.type         = xIceCandidateType_Host;

  struct sockaddr_in *a4 = reinterpret_cast<struct sockaddr_in *>(&orig.addr);
  a4->sin_family         = AF_INET;
  a4->sin_port           = htons(8080);
  inet_pton(AF_INET, "10.0.0.1", &a4->sin_addr);

  char buf[256];
  int  len = xIceSdpEncodeCandidate(&orig, buf, sizeof(buf));
  ASSERT_GT(len, 0);

  xIceCandidate decoded;
  ASSERT_EQ(xIceSdpDecodeCandidate(buf, &decoded), xErrno_Ok);

  EXPECT_STREQ(decoded.foundation, orig.foundation);
  EXPECT_EQ(decoded.component_id, orig.component_id);
  EXPECT_EQ(decoded.priority, orig.priority);
  EXPECT_EQ(decoded.type, orig.type);
}

/* ───────────────────── Full SDP ───────────────────── */

TEST(SdpTest, FullSdpEncodeDecodeRoundTrip) {
  xIceCandidate cands[2];
  memset(cands, 0, sizeof(cands));

  strncpy(cands[0].foundation, "1", XICE_FOUNDATION_MAX_LEN);
  cands[0].component_id  = 1;
  cands[0].priority      = 2130706431;
  cands[0].type          = xIceCandidateType_Host;
  struct sockaddr_in *a0 = reinterpret_cast<struct sockaddr_in *>(&cands[0].addr);
  a0->sin_family         = AF_INET;
  a0->sin_port           = htons(5000);
  inet_pton(AF_INET, "192.168.1.1", &a0->sin_addr);

  strncpy(cands[1].foundation, "2", XICE_FOUNDATION_MAX_LEN);
  cands[1].component_id  = 1;
  cands[1].priority      = 1694498815;
  cands[1].type          = xIceCandidateType_Srflx;
  struct sockaddr_in *a1 = reinterpret_cast<struct sockaddr_in *>(&cands[1].addr);
  a1->sin_family         = AF_INET;
  a1->sin_port           = htons(3000);
  inet_pton(AF_INET, "203.0.113.5", &a1->sin_addr);
  struct sockaddr_in *r1 = reinterpret_cast<struct sockaddr_in *>(&cands[1].rel_addr);
  r1->sin_family         = AF_INET;
  r1->sin_port           = htons(5000);
  inet_pton(AF_INET, "192.168.1.1", &r1->sin_addr);

  char sdp[XSDP_MAX_SIZE];
  int  len = xIceSdpEncode("myufrag", "mysupersecretpassword22", cands, 2, true, sdp, sizeof(sdp));
  ASSERT_GT(len, 0);

  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, len, &parsed), xErrno_Ok);

  EXPECT_STREQ(parsed.ice_ufrag, "myufrag");
  EXPECT_STREQ(parsed.ice_pwd, "mysupersecretpassword22");
  EXPECT_TRUE(parsed.trickle);
  EXPECT_FALSE(parsed.end_of_candidates);
  EXPECT_EQ(parsed.candidate_count, 2);

  EXPECT_STREQ(parsed.candidates[0].foundation, "1");
  EXPECT_EQ(parsed.candidates[0].type, xIceCandidateType_Host);
  EXPECT_STREQ(parsed.candidates[1].foundation, "2");
  EXPECT_EQ(parsed.candidates[1].type, xIceCandidateType_Srflx);
}

TEST(SdpTest, DecodeMissingUfragFails) {
  const char *sdp = "v=0\r\na=ice-pwd:password\r\n";
  xIceSdp     parsed;
  EXPECT_NE(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
}

TEST(SdpTest, DecodeMissingPwdFails) {
  const char *sdp = "v=0\r\na=ice-ufrag:ufrag\r\n";
  xIceSdp     parsed;
  EXPECT_NE(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
}

TEST(SdpTest, DecodeEndOfCandidates) {
  const char *sdp = "v=0\r\n"
                    "a=ice-ufrag:test\r\n"
                    "a=ice-pwd:testpassword1234567890\r\n"
                    "a=end-of-candidates\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  EXPECT_TRUE(parsed.end_of_candidates);
}

TEST(SdpTest, DecodeInvalidCandidateLineSkipped) {
  const char *sdp = "v=0\r\n"
                    "a=ice-ufrag:test\r\n"
                    "a=ice-pwd:testpassword1234567890\r\n"
                    "a=candidate:garbage line\r\n"
                    "a=candidate:1 1 UDP 100 10.0.0.1 5000 typ host\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  /* Only the valid candidate should be parsed */
  EXPECT_EQ(parsed.candidate_count, 1);
}

TEST(SdpTest, DecodeCandidateAcceptsLowercaseUdpAndExtensions) {
  const char   *line = "a=candidate:1 1 udp 2122260223 192.0.2.1 50000 typ host generation 0 "
                       "ufrag test network-cost 999";
  xIceCandidate cand;
  ASSERT_EQ(xIceSdpDecodeCandidate(line, &cand), xErrno_Ok);
  EXPECT_STREQ(cand.foundation, "1");
  EXPECT_EQ(cand.component_id, 1);
  EXPECT_EQ(cand.transport, 0);
  EXPECT_EQ(cand.priority, 2122260223u);
  EXPECT_EQ(cand.type, xIceCandidateType_Host);
  EXPECT_EQ(cand.addr.ss_family, AF_INET);
  EXPECT_EQ(xSockaddrPort(reinterpret_cast<const struct sockaddr *>(&cand.addr)), 50000);
}

TEST(SdpTest, DecodeCandidateRejectsUnsupportedTransportAndBadNumbers) {
  xIceCandidate cand;
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 1 TCP 100 192.0.2.1 5000 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 1 UDPV6 100 192.0.2.1 5000 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 0 UDP 100 192.0.2.1 5000 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 257 UDP 100 192.0.2.1 5000 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 1 UDP 4294967296 192.0.2.1 5000 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate("a=candidate:1 1 UDP 1 192.0.2.1 65536 typ host", &cand),
            xErrno_Ok);
  EXPECT_NE(xIceSdpDecodeCandidate(
              "a=candidate:1 1 UDP 1 192.0.2.1 5000 typ srflx raddr 0.0.0.0 rport 65536", &cand),
            xErrno_Ok);
  EXPECT_NE(
    xIceSdpDecodeCandidate("a=candidate:1 1 UDP 1 192.0.2.1 5000 typ srflx rport 5000", &cand),
    xErrno_Ok);
}

TEST(SdpTest, DecodeCandidateRejectsOversizedFoundationAndDigits) {
  xIceCandidate cand;
  EXPECT_NE(
    xIceSdpDecodeCandidate(
      "a=candidate:12345678901234567890123456789012 1 UDP 1 192.0.2.1 5000 typ host", &cand),
    xErrno_Ok);

  const char *long_numbers = "a=candidate:1 1 UDP 429496729512345678901 192.0.2.1 5000 typ host";
  EXPECT_NE(xIceSdpDecodeCandidate(long_numbers, &cand), xErrno_Ok);
}

TEST(SdpTest, DecodeCandidateAllowsHiddenRelatedAddressPortZero) {
  const char   *line = "a=candidate:1 1 UDP 1 192.0.2.1 5000 typ srflx raddr 0.0.0.0 rport 0";
  xIceCandidate cand;
  ASSERT_EQ(xIceSdpDecodeCandidate(line, &cand), xErrno_Ok);
  EXPECT_EQ(cand.type, xIceCandidateType_Srflx);
  EXPECT_EQ(cand.rel_addr.ss_family, AF_INET);
  EXPECT_EQ(xSockaddrPort(reinterpret_cast<const struct sockaddr *>(&cand.rel_addr)), 0);
}

TEST(SdpTest, DecodeCandidateSkipsLocalAndPreservesOrder) {
  const char *sdp = "v=0\r\n"
                    "a=ice-ufrag:test\r\n"
                    "a=ice-pwd:testpassword1234567890\r\n"
                    "a=candidate:1 1 UDP 100 fe80::1 5000 typ host generation 0 ufrag test "
                    "network-cost 999\r\n"
                    "a=candidate:2 1 UDP 200 10.0.0.1 5000 typ host\r\n"
                    "a=candidate:3 1 UDP 300 abc123.local 5000 typ host\r\n"
                    "a=candidate:4 1 UDP 400 2001:db8::1 6000 typ host\r\n"
                    "a=candidate:5 1 UDP 500 192.0.2.1 7000 typ srflx raddr 0.0.0.0 rport 0\r\n";

  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  ASSERT_EQ(parsed.candidate_count, 4);
  EXPECT_STREQ(parsed.candidates[0].foundation, "1");
  EXPECT_EQ(parsed.candidates[0].addr.ss_family, AF_INET6);
  EXPECT_STREQ(parsed.candidates[1].foundation, "2");
  EXPECT_EQ(parsed.candidates[1].addr.ss_family, AF_INET);
  EXPECT_STREQ(parsed.candidates[2].foundation, "4");
  EXPECT_EQ(parsed.candidates[2].addr.ss_family, AF_INET6);
  EXPECT_STREQ(parsed.candidates[3].foundation, "5");
  EXPECT_EQ(parsed.candidates[3].type, xIceCandidateType_Srflx);
}

TEST(SdpTest, DecodeCandidateSkipsTcpAndMalformedLines) {
  const char *sdp = "v=0\r\n"
                    "a=ice-ufrag:test\r\n"
                    "a=ice-pwd:testpassword1234567890\r\n"
                    "a=candidate:1 1 TCP 100 192.0.2.1 5000 typ host\r\n"
                    "a=candidate:2 1 UDP 4294967296 192.0.2.2 5000 typ host\r\n"
                    "a=candidate:3 1 UDP 100 192.0.2.3 5000 typ host\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  ASSERT_EQ(parsed.candidate_count, 1);
  EXPECT_STREQ(parsed.candidates[0].foundation, "3");
}

TEST(SdpTest, CandidateIPv6RoundTrip) {
  xIceCandidate host;
  init_host_candidate(&host, "7", "2001:db8::1", 6000, AF_INET6);
  host.type                = xIceCandidateType_Host;
  struct sockaddr_in6 *rel = reinterpret_cast<struct sockaddr_in6 *>(&host.rel_addr);
  rel->sin6_family         = AF_INET6;

  char host_line[256];
  int  host_len = xIceSdpEncodeCandidate(&host, host_line, sizeof(host_line));
  ASSERT_GT(host_len, 0);
  EXPECT_NE(strstr(host_line, "2001:db8::1"), nullptr);
  EXPECT_NE(strstr(host_line, "6000"), nullptr);

  xIceCandidate decoded;
  ASSERT_EQ(xIceSdpDecodeCandidate(host_line, &decoded), xErrno_Ok);
  EXPECT_EQ(decoded.addr.ss_family, AF_INET6);
  EXPECT_EQ(xSockaddrPort(reinterpret_cast<const struct sockaddr *>(&decoded.addr)), 6000);

  char ip[INET6_ADDRSTRLEN];
  EXPECT_STREQ(
    xSockaddrIP(reinterpret_cast<const struct sockaddr *>(&decoded.addr), ip, sizeof(ip)),
    "2001:db8::1");

  xIceCandidate srflx;
  init_host_candidate(&srflx, "8", "2001:db8::2", 7000, AF_INET6);
  srflx.type = xIceCandidateType_Srflx;
  rel        = reinterpret_cast<struct sockaddr_in6 *>(&srflx.rel_addr);
  memset(rel, 0, sizeof(*rel));
  rel->sin6_family = AF_INET6;
  rel->sin6_port   = htons(6000);
  inet_pton(AF_INET6, "2001:db8::1", &rel->sin6_addr);

  char srflx_line[256];
  int  srflx_len = xIceSdpEncodeCandidate(&srflx, srflx_line, sizeof(srflx_line));
  ASSERT_GT(srflx_len, 0);
  EXPECT_NE(strstr(srflx_line, "typ srflx"), nullptr);
  EXPECT_NE(strstr(srflx_line, "raddr 2001:db8::1"), nullptr);
  EXPECT_NE(strstr(srflx_line, "rport 6000"), nullptr);

  ASSERT_EQ(xIceSdpDecodeCandidate(srflx_line, &decoded), xErrno_Ok);
  EXPECT_EQ(decoded.rel_addr.ss_family, AF_INET6);
  EXPECT_EQ(xSockaddrPort(reinterpret_cast<const struct sockaddr *>(&decoded.rel_addr)), 6000);
}

/* ───────────────────── WebRTC SDP ───────────────────── */

const char *const kBrowserOffer =
  "v=0\r\n"
  "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
  "s=-\r\n"
  "t=0 0\r\n"
  "a=group:BUNDLE 0\r\n"
  "a=extmap-allow-mixed\r\n"
  "a=msid-semantic: WMS\r\n"
  "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
  "c=IN IP4 0.0.0.0\r\n"
  "a=ice-ufrag:ErQd\r\n"
  "a=ice-pwd:4nko/LzAbON3djcwBjBEpN5V\r\n"
  "a=ice-options:trickle\r\n"
  "a=fingerprint:sha-256 "
  "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
  "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
  "a=setup:actpass\r\n"
  "a=mid:0\r\n"
  "a=sctp-port:5000\r\n"
  "a=max-message-size:262144\r\n"
  "a=candidate:1 1 UDP 2122260223 192.168.1.10 50000 typ host generation 0 ufrag ErQd "
  "network-cost 999\r\n"
  "a=candidate:2 1 UDP 1686052607 203.0.113.10 50000 typ srflx raddr 192.168.1.10 rport "
  "50000 generation 0 ufrag ErQd network-cost 999\r\n"
  "a=candidate:3 1 UDP 2122194687 2001:db8::10 50000 typ host generation 0 ufrag ErQd "
  "network-cost 999\r\n"
  "a=candidate:4 1 UDP 1686052607 a1b2c3.local 50000 typ host generation 0 ufrag ErQd\r\n";

TEST(SdpTest, DecodeBrowserDataChannelOffer) {
  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(kBrowserOffer, strlen(kBrowserOffer), &parsed), xErrno_Ok);

  EXPECT_STREQ(parsed.ice_ufrag, "ErQd");
  EXPECT_STREQ(parsed.ice_pwd, "4nko/LzAbON3djcwBjBEpN5V");
  EXPECT_TRUE(parsed.is_webrtc);
  EXPECT_TRUE(parsed.trickle);
  EXPECT_EQ(parsed.setup, xIceSdpSetup_Actpass);
  EXPECT_STREQ(parsed.mid, "0");
  EXPECT_EQ(parsed.sctp_port, 5000);
  EXPECT_EQ(parsed.max_message_size, 262144u);
  EXPECT_STREQ(parsed.fingerprint, kSha256Fingerprint);
  EXPECT_EQ(parsed.candidate_count, 3);
  EXPECT_EQ(parsed.candidates[0].addr.ss_family, AF_INET);
  EXPECT_EQ(parsed.candidates[1].type, xIceCandidateType_Srflx);
  EXPECT_EQ(parsed.candidates[2].addr.ss_family, AF_INET6);
}

TEST(SdpTest, DecodeBrowserDataChannelAnswer) {
  const char *answer = "v=0\r\n"
                       "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
                       "s=-\r\n"
                       "t=0 0\r\n"
                       "a=group:BUNDLE 0\r\n"
                       "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                       "c=IN IP4 0.0.0.0\r\n"
                       "a=mid:0\r\n"
                       "a=ice-ufrag:answerufrag\r\n"
                       "a=ice-pwd:answerpassword1234567890\r\n"
                       "a=fingerprint:sha-256 "
                       "11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:"
                       "11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
                       "a=setup:active\r\n"
                       "a=sctp-port:5000\r\n"
                       "a=end-of-candidates\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(answer, strlen(answer), &parsed), xErrno_Ok);
  EXPECT_TRUE(parsed.is_webrtc);
  EXPECT_EQ(parsed.setup, xIceSdpSetup_Active);
  EXPECT_STREQ(parsed.mid, "0");
  EXPECT_EQ(parsed.sctp_port, 5000);
  EXPECT_EQ(parsed.max_message_size, 65536u);
  EXPECT_TRUE(parsed.end_of_candidates);
}

TEST(SdpTest, DecodeLfLineEndings) {
  std::string lf;
  for (const char *p = kBrowserOffer; *p; p++) {
    if (*p == '\r') continue;
    lf.push_back(*p);
  }

  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(lf.data(), lf.size(), &parsed), xErrno_Ok);
  EXPECT_STREQ(parsed.ice_ufrag, "ErQd");
  EXPECT_STREQ(parsed.mid, "0");
  EXPECT_EQ(parsed.max_message_size, 262144u);
  EXPECT_EQ(parsed.candidate_count, 3);
}

TEST(SdpTest, DecodeMaxMessageSizeZeroAndExplicitValue) {
  const char *unlimited = "v=0\r\n"
                          "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                          "a=ice-ufrag:test\r\n"
                          "a=ice-pwd:testpassword1234567890\r\n"
                          "a=fingerprint:sha-256 "
                          "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                          "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                          "a=setup:active\r\n"
                          "a=sctp-port:5000\r\n"
                          "a=max-message-size:0\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(unlimited, strlen(unlimited), &parsed), xErrno_Ok);
  EXPECT_EQ(parsed.max_message_size, 0u);

  const char *explicit_value = "v=0\r\n"
                               "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                               "a=ice-ufrag:test\r\n"
                               "a=ice-pwd:testpassword1234567890\r\n"
                               "a=fingerprint:sha-256 "
                               "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                               "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                               "a=setup:active\r\n"
                               "a=sctp-port:5000\r\n"
                               "a=max-message-size:123456\r\n";
  ASSERT_EQ(xIceSdpDecode(explicit_value, strlen(explicit_value), &parsed), xErrno_Ok);
  EXPECT_EQ(parsed.max_message_size, 123456u);
}

TEST(SdpTest, SessionAndMediaAttributeScoping) {
  const char *sdp = "v=0\r\n"
                    "a=ice-ufrag:sessionufrag\r\n"
                    "a=ice-pwd:sessionpassword1234567890\r\n"
                    "a=ice-options:ice2 trickle\r\n"
                    "a=setup:passive\r\n"
                    "a=fingerprint:sha-256 "
                    "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                    "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                    "m=audio 9 UDP/TLS/RTP/SAVPF 0\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=mid:audio\r\n"
                    "a=sctp-port:9999\r\n"
                    "a=setup:active\r\n"
                    "a=max-message-size:1\r\n"
                    "a=ice-ufrag:audioufrag\r\n"
                    "a=ice-pwd:audiopassword1234567890\r\n"
                    "a=candidate:1 1 UDP 100 10.0.0.1 5000 typ host\r\n"
                    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=mid:data\r\n"
                    "a=ice-ufrag:mediaufrag\r\n"
                    "a=ice-pwd:mediapassword1234567890\r\n"
                    "a=setup:actpass\r\n"
                    "a=sctp-port:5000\r\n"
                    "a=max-message-size:65536\r\n"
                    "a=candidate:2 1 UDP 200 2001:db8::2 6000 typ host\r\n"
                    "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "a=mid:video\r\n"
                    "a=sctp-port:8888\r\n"
                    "a=setup:passive\r\n"
                    "a=max-message-size:2\r\n"
                    "a=candidate:3 1 UDP 300 10.0.0.3 5000 typ host\r\n";

  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  EXPECT_TRUE(parsed.trickle);
  EXPECT_STREQ(parsed.mid, "data");
  EXPECT_STREQ(parsed.ice_ufrag, "mediaufrag");
  EXPECT_STREQ(parsed.ice_pwd, "mediapassword1234567890");
  EXPECT_EQ(parsed.setup, xIceSdpSetup_Actpass);
  EXPECT_EQ(parsed.sctp_port, 5000);
  EXPECT_EQ(parsed.max_message_size, 65536u);
  EXPECT_EQ(parsed.candidate_count, 1);
  EXPECT_STREQ(parsed.candidates[0].foundation, "2");
}

TEST(SdpTest, EncodeWebRTCSdpWithMediaPropertiesAndCandidates) {
  xIceCandidate candidates[2];
  init_host_candidate(&candidates[0], "10", "192.168.1.10", 50000);
  init_host_candidate(&candidates[1], "11", "2001:db8::10", 50000, AF_INET6);

  char sdp[XSDP_MAX_SIZE];
  int  len = xIceSdpEncodeWebRTC("user1234", "pass5678", candidates, 2, true, kSha256Fingerprint,
                                 xIceSdpSetup_Actpass, "datachannel", 5000, sdp, sizeof(sdp));
  ASSERT_GT(len, 0);
  sdp[len] = '\0';
  std::string text(sdp);

  EXPECT_NE(text.find("a=group:BUNDLE datachannel\r\n"), std::string::npos);
  EXPECT_NE(text.find("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=mid:datachannel\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=ice-ufrag:user1234\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=ice-pwd:pass5678\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=fingerprint:sha-256 "), std::string::npos);
  EXPECT_NE(text.find("a=setup:actpass\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=sctp-port:5000\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=max-message-size:65536\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=ice-options:trickle\r\n"), std::string::npos);
  EXPECT_NE(text.find("a=candidate:10 1 UDP"), std::string::npos);
  EXPECT_NE(text.find("a=candidate:11 1 UDP"), std::string::npos);
  EXPECT_LT(text.find("a=candidate:10"), text.find("a=candidate:11"));

  xIceSdp parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, static_cast<size_t>(len), &parsed), xErrno_Ok);
  EXPECT_TRUE(parsed.is_webrtc);
  EXPECT_STREQ(parsed.mid, "datachannel");
  EXPECT_EQ(parsed.sctp_port, 5000);
  EXPECT_EQ(parsed.max_message_size, 65536u);
  EXPECT_EQ(parsed.candidate_count, 2);
  EXPECT_EQ(parsed.candidates[0].addr.ss_family, AF_INET);
  EXPECT_EQ(parsed.candidates[1].addr.ss_family, AF_INET6);
}

TEST(SdpTest, DecodeRejectsInvalidWebRtcSetupSctpAndMessageSize) {
  const char *base = "v=0\r\n"
                     "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                     "a=ice-ufrag:test\r\n"
                     "a=ice-pwd:testpassword1234567890\r\n"
                     "a=fingerprint:sha-256 "
                     "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                     "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                     "a=setup:actpass\r\n"
                     "a=sctp-port:5000\r\n";

  std::string invalid_setup(base);
  const auto  setup_pos = invalid_setup.find("a=setup:actpass");
  ASSERT_NE(setup_pos, std::string::npos);
  invalid_setup.replace(setup_pos, strlen("a=setup:actpass"), "a=setup:holdconn");
  xIceSdp parsed;
  EXPECT_EQ(xIceSdpDecode(invalid_setup.c_str(), invalid_setup.size(), &parsed), xErrno_InvalidArg);

  std::string zero_sctp(base);
  const auto  sctp_pos = zero_sctp.find("a=sctp-port:5000");
  ASSERT_NE(sctp_pos, std::string::npos);
  zero_sctp.replace(sctp_pos, strlen("a=sctp-port:5000"), "a=sctp-port:0");
  EXPECT_EQ(xIceSdpDecode(zero_sctp.c_str(), zero_sctp.size(), &parsed), xErrno_InvalidArg);

  std::string bad_size(base);
  bad_size += "a=max-message-size:12x\r\n";
  EXPECT_EQ(xIceSdpDecode(bad_size.c_str(), bad_size.size(), &parsed), xErrno_InvalidArg);
}

TEST(SdpTest, DecodeWebRTCRequiresSetupAndSctpPort) {
  const char *no_setup = "v=0\r\n"
                         "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                         "a=ice-ufrag:test\r\n"
                         "a=ice-pwd:testpassword1234567890\r\n"
                         "a=fingerprint:sha-256 "
                         "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                         "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                         "a=sctp-port:5000\r\n";
  xIceSdp     parsed;
  EXPECT_EQ(xIceSdpDecode(no_setup, strlen(no_setup), &parsed), xErrno_InvalidArg);

  const char *no_sctp = "v=0\r\n"
                        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                        "a=ice-ufrag:test\r\n"
                        "a=ice-pwd:testpassword1234567890\r\n"
                        "a=fingerprint:sha-256 "
                        "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                        "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n"
                        "a=setup:active\r\n";
  EXPECT_EQ(xIceSdpDecode(no_sctp, strlen(no_sctp), &parsed), xErrno_InvalidArg);
}

TEST(SdpTest, DecodePureIceWithoutWebRtcFields) {
  const char *sdp = "v=0\r\n"
                    "m=application 9 UDP/ICE 0\r\n"
                    "a=ice-ufrag:trickleufrag\r\n"
                    "a=ice-pwd:tricklepassword1234567890\r\n"
                    "a=ice-options:trickle\r\n"
                    "a=end-of-candidates\r\n"
                    "a=candidate:1 1 UDP 2130706431 127.0.0.1 9999 typ host\r\n";
  xIceSdp     parsed;
  ASSERT_EQ(xIceSdpDecode(sdp, strlen(sdp), &parsed), xErrno_Ok);
  EXPECT_FALSE(parsed.is_webrtc);
  EXPECT_TRUE(parsed.trickle);
  EXPECT_TRUE(parsed.end_of_candidates);
  EXPECT_EQ(parsed.sctp_port, 0);
  EXPECT_EQ(parsed.max_message_size, 65536u);
  EXPECT_EQ(parsed.candidate_count, 1);
}

TEST(SdpTest, DecodeRejectsEmbeddedNulAndOversizedCriticalFields) {
  xIceSdp    parsed;
  const char nulSdp[] = "v=0\r\n"
                        "a=ice-ufrag:test\r\n"
                        "a=ice-pwd:testpassword1234567890\r\n"
                        "a=mid:0\r\n";
  EXPECT_EQ(xIceSdpDecode(nulSdp, sizeof(nulSdp) - 1, &parsed), xErrno_Ok);
  EXPECT_EQ(xIceSdpDecode(nulSdp, sizeof(nulSdp), &parsed), xErrno_InvalidArg);
  EXPECT_EQ(xIceSdpDecode(nulSdp, static_cast<size_t>(-1), &parsed), xErrno_InvalidArg);

  std::string long_ufrag = "v=0\r\n"
                           "m=application 9 UDP/ICE 0\r\n"
                           "a=ice-ufrag:";
  long_ufrag.append(XICE_UFRAG_MAX_LEN, 'a');
  long_ufrag += "\r\n"
                "a=ice-pwd:testpassword1234567890\r\n";
  EXPECT_EQ(xIceSdpDecode(long_ufrag.c_str(), long_ufrag.size(), &parsed), xErrno_InvalidArg);

  std::string long_pwd = "v=0\r\n"
                         "m=application 9 UDP/ICE 0\r\n"
                         "a=ice-ufrag:test\r\n"
                         "a=ice-pwd:";
  long_pwd.append(XICE_PWD_MAX_LEN, 'b');
  long_pwd += "\r\n";
  EXPECT_EQ(xIceSdpDecode(long_pwd.c_str(), long_pwd.size(), &parsed), xErrno_InvalidArg);

  std::string long_fingerprint = "v=0\r\n"
                                 "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                                 "a=ice-ufrag:test\r\n"
                                 "a=ice-pwd:testpassword1234567890\r\n"
                                 "a=setup:active\r\n"
                                 "a=sctp-port:5000\r\n"
                                 "a=fingerprint:";
  long_fingerprint.append(XSDP_MAX_FINGERPRINT_LEN, 'F');
  long_fingerprint += "\r\n";
  EXPECT_EQ(xIceSdpDecode(long_fingerprint.c_str(), long_fingerprint.size(), &parsed),
            xErrno_InvalidArg);

  std::string long_mid = "v=0\r\n"
                         "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                         "a=ice-ufrag:test\r\n"
                         "a=ice-pwd:testpassword1234567890\r\n"
                         "a=setup:active\r\n"
                         "a=sctp-port:5000\r\n"
                         "a=mid:";
  long_mid.append(XSDP_MAX_MID_LEN, 'm');
  long_mid += "\r\n";
  EXPECT_EQ(xIceSdpDecode(long_mid.c_str(), long_mid.size(), &parsed), xErrno_InvalidArg);

  const size_t impossible = std::numeric_limits<size_t>::max();
  EXPECT_EQ(xIceSdpDecode("v=0\r\n", impossible, &parsed), xErrno_InvalidArg);
}
