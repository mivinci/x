/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ws_frame_test.cpp - WebSocket frame masking unit tests
 */

#include "ws_deflate.h"
#include "ws_frame.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/buf/io.h>

/* ═══════════════════════════════════════════════════════════════════
 *  Helper: encode a frame, then parse it back
 * ═══════════════════════════════════════════════════════════════════
 */

static void encode_then_parse(const char *payload, size_t len, int masked, int expect_masked) {
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncode(&io, 1, XWS_OPCODE_TEXT, payload, len, masked);
  ASSERT_EQ(rc, 0);

  xWsFrameParser parser;
  xWsFrameParserInit(&parser, expect_masked);

  xWsFrameResult result = xWsFrameParse(&parser, &io);
  ASSERT_EQ(result, xWsFrameResult_Ok);

  EXPECT_EQ(parser.frame.fin, 1);
  EXPECT_EQ(parser.frame.opcode, XWS_OPCODE_TEXT);
  EXPECT_EQ(parser.frame.masked, masked ? 1 : 0);
  EXPECT_EQ(parser.frame.payload_len, static_cast<uint64_t>(len));

  if (len > 0) {
    ASSERT_NE(parser.frame.payload, nullptr);
    EXPECT_EQ(memcmp(parser.frame.payload, payload, len), 0);
  }

  free(parser.frame.payload);
  xIOBufferDeinit(&io);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Tests: masked encode → decode round-trip
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsFrameMask, MaskedEncodeDecodeSmall) {
  /* Small payload: "Hello" */
  encode_then_parse("Hello", 5, /*masked=*/1,
                    /*expect_masked=*/1);
}

TEST(WsFrameMask, MaskedEncodeDecodeEmpty) {
  /* Empty payload */
  encode_then_parse(nullptr, 0, /*masked=*/1,
                    /*expect_masked=*/1);
}

TEST(WsFrameMask, MaskedEncodeDecodeLarge) {
  /* Large payload: 4096 bytes */
  std::vector<char> data(4096, 'A');
  for (size_t i = 0; i < data.size(); i++) {
    data[i] = static_cast<char>(i & 0xFF);
  }
  encode_then_parse(data.data(), data.size(), /*masked=*/1,
                    /*expect_masked=*/1);
}

TEST(WsFrameMask, MaskedEncodeDecodeMedium) {
  /* Medium payload: 200 bytes (triggers 16-bit length) */
  std::string data(200, 'X');
  encode_then_parse(data.c_str(), data.size(), /*masked=*/1,
                    /*expect_masked=*/1);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Tests: unmasked encode → decode (server behavior)
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsFrameMask, UnmaskedEncodeDecodeSmall) {
  encode_then_parse("World", 5, /*masked=*/0,
                    /*expect_masked=*/0);
}

TEST(WsFrameMask, UnmaskedEncodeDecodeEmpty) {
  encode_then_parse(nullptr, 0, /*masked=*/0,
                    /*expect_masked=*/0);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Tests: parser rejects frames with wrong mask bit
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsFrameMask, ServerRejectsUnmaskedFrame) {
  /* Server parser (expect_masked=1) should reject unmasked */
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncode(&io, 1, XWS_OPCODE_TEXT, "test", 4, /*masked=*/0);
  ASSERT_EQ(rc, 0);

  xWsFrameParser parser;
  xWsFrameParserInit(&parser, /*expect_masked=*/1);

  xWsFrameResult result = xWsFrameParse(&parser, &io);
  EXPECT_EQ(result, xWsFrameResult_Error);

  xIOBufferDeinit(&io);
}

TEST(WsFrameMask, ClientRejectsMaskedFrame) {
  /* Client parser (expect_masked=0) should reject masked */
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncode(&io, 1, XWS_OPCODE_TEXT, "test", 4, /*masked=*/1);
  ASSERT_EQ(rc, 0);

  xWsFrameParser parser;
  xWsFrameParserInit(&parser, /*expect_masked=*/0);

  xWsFrameResult result = xWsFrameParse(&parser, &io);
  EXPECT_EQ(result, xWsFrameResult_Error);

  xIOBufferDeinit(&io);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Tests: masked wire format correctness
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsFrameMask, MaskedWireFormatHasMaskBit) {
  /* Verify the MASK bit is set in the wire format */
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncode(&io, 1, XWS_OPCODE_TEXT, "Hi", 2, /*masked=*/1);
  ASSERT_EQ(rc, 0);

  /* Masked frame: 2-byte header + 4-byte mask key + 2 payload
   * = 8 bytes total */
  size_t total = xIOBufferLen(&io);
  EXPECT_EQ(total, 2u + 4u + 2u);

  uint8_t buf[16];
  xIOBufferRead(&io, buf, total);

  /* byte 0: FIN=1, opcode=TEXT */
  EXPECT_EQ(buf[0], 0x81);
  /* byte 1: MASK=1, len=2 */
  EXPECT_EQ(buf[1], 0x82);

  /* bytes 2-5: masking key (non-deterministic, just check
   * that payload is XOR'd) */
  uint8_t key[4];
  memcpy(key, buf + 2, 4);
  uint8_t decoded[2];
  decoded[0] = buf[6] ^ key[0];
  decoded[1] = buf[7] ^ key[1];
  EXPECT_EQ(decoded[0], 'H');
  EXPECT_EQ(decoded[1], 'i');

  xIOBufferDeinit(&io);
}

TEST(WsFrameMask, UnmaskedWireFormatNoMaskBit) {
  /* Verify the MASK bit is NOT set for unmasked frames */
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncode(&io, 1, XWS_OPCODE_TEXT, "Hi", 2, /*masked=*/0);
  ASSERT_EQ(rc, 0);

  size_t total = xIOBufferLen(&io);
  EXPECT_EQ(total, 2u + 2u); /* no mask key */

  uint8_t buf[8];
  xIOBufferRead(&io, buf, total);

  EXPECT_EQ(buf[0], 0x81);
  EXPECT_EQ(buf[1], 0x02); /* no MASK bit */
  EXPECT_EQ(buf[2], 'H');
  EXPECT_EQ(buf[3], 'i');

  xIOBufferDeinit(&io);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Tests: masked Close frame round-trip
 * ═══════════════════════════════════════════════════════════════════
 */

TEST(WsFrameMask, MaskedCloseFrame) {
  xIOBuffer io;
  xIOBufferInit(&io);

  int rc = xWsFrameEncodeClose(&io, 1000, "bye", 3,
                               /*masked=*/1);
  ASSERT_EQ(rc, 0);

  xWsFrameParser parser;
  xWsFrameParserInit(&parser, /*expect_masked=*/1);

  xWsFrameResult result = xWsFrameParse(&parser, &io);
  ASSERT_EQ(result, xWsFrameResult_Ok);

  EXPECT_EQ(parser.frame.opcode, XWS_OPCODE_CLOSE);
  EXPECT_EQ(parser.frame.masked, 1);
  /* payload: 2-byte code + 3-byte reason = 5 */
  EXPECT_EQ(parser.frame.payload_len, 5u);

  /* Verify close code (network byte order) */
  uint16_t code = static_cast<uint16_t>((parser.frame.payload[0] << 8) | parser.frame.payload[1]);
  EXPECT_EQ(code, 1000);
  EXPECT_EQ(memcmp(parser.frame.payload + 2, "bye", 3), 0);

  free(parser.frame.payload);
  xIOBufferDeinit(&io);
}

TEST(WsFrameLimit, RejectsMalformedHeadersBeforeAllocation) {
  const uint8_t invalid[][10] = {
    {0x82, 126, 0, 125},                       // 16-bit length for a short frame
    {0x82, 127, 0, 0, 0, 0, 0, 0, 0xff, 0xff}, // 64-bit length for a 16-bit frame
    {0x82, 127, 0x80},                         // reserved high bit
    {0x82, 127, 0, 0, 0, 0, 1, 0, 0, 1},       // 16 MiB + 1
    {0x83, 0},                                 // reserved data opcode
    {0x8b, 0},                                 // reserved control opcode
    {0xc0, 0},                                 // RSV1 on a continuation
    {0x89, 126},                               // extended control frame
  };
  for (const auto &header : invalid) {
    xIOBuffer io;
    xIOBufferInit(&io);
    xIOBufferAppend(&io, header, sizeof(header));
    xWsFrameParser parser;
    xWsFrameParserInit(&parser, 0);
    parser.allow_rsv1 = 1;
    EXPECT_EQ(xWsFrameParse(&parser, &io), xWsFrameResult_Error);
    EXPECT_EQ(parser.frame.payload, nullptr);
    xIOBufferDeinit(&io);
  }
}

TEST(WsFrameLimit, AcceptsExactDefaultLengthBoundary) {
  xIOBuffer io;
  xIOBufferInit(&io);

  /* Masked, FIN + BINARY, 64-bit length = 16 MiB exactly */
  uint8_t hdr[] = {0x82, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
  xIOBufferAppend(&io, hdr, sizeof(hdr));

  xWsFrameParser parser;
  xWsFrameParserInit(&parser, 1);

  EXPECT_EQ(xWsFrameParse(&parser, &io), xWsFrameResult_NeedMore);
  EXPECT_EQ(parser.frame.payload_len, static_cast<uint64_t>(16 * 1024 * 1024));
  EXPECT_EQ(parser.frame.payload, nullptr);

  xIOBufferDeinit(&io);
}

#ifdef XHTTP_WS_DEFLATE
static xWsDeflateCtx *ws_test_deflate_create(int no_context_takeover) {
  xWsDeflateParams params           = {};
  params.enabled                    = 1;
  params.server_max_window_bits     = 15;
  params.client_max_window_bits     = 15;
  params.server_no_context_takeover = no_context_takeover;
  params.client_no_context_takeover = no_context_takeover;
  return xWsDeflateCreate(&params, 0);
}

static uint8_t *ws_test_deflate_compress(xWsDeflateCtx *ctx, const uint8_t *payload, size_t len,
                                         size_t *out_len) {
  uint8_t *out = nullptr;
  *out_len     = 0;
  if (xWsDeflateCompress(ctx, payload, len, &out, out_len) != 0) return nullptr;
  return out;
}

TEST(WsDeflateLimit, AcceptsExactExpandedLengthAndRejectsBelow) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(1);
  ASSERT_NE(ctx, nullptr);

  size_t   len   = 3000;
  uint8_t *input = static_cast<uint8_t *>(malloc(len));
  ASSERT_NE(input, nullptr);
  memset(input, 'A', len);

  size_t   comp_len = 0;
  uint8_t *comp     = ws_test_deflate_compress(ctx, input, len, &comp_len);
  ASSERT_NE(comp, nullptr);
  EXPECT_LT(comp_len, len);

  uint8_t *out     = nullptr;
  size_t   out_len = 0;
  ASSERT_EQ(xWsDeflateDecompressLimited(ctx, comp, comp_len, &out, &out_len, len), 0);
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out_len, len);
  EXPECT_EQ(memcmp(out, input, len), 0);
  free(out);

  out     = nullptr;
  out_len = 99;
  EXPECT_EQ(xWsDeflateDecompressLimited(ctx, comp, comp_len, &out, &out_len, len - 1), -2);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  free(comp);
  free(input);
  xWsDeflateDestroy(ctx);
}

TEST(WsDeflateLimit, StopsCompressedExpansionAtLimit) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(1);
  ASSERT_NE(ctx, nullptr);

  size_t   len   = 16384;
  uint8_t *input = static_cast<uint8_t *>(malloc(len));
  ASSERT_NE(input, nullptr);
  memset(input, 'A', len);

  size_t   comp_len = 0;
  uint8_t *comp     = ws_test_deflate_compress(ctx, input, len, &comp_len);
  ASSERT_NE(comp, nullptr);
  EXPECT_LT(comp_len, 128u);

  uint8_t *out     = nullptr;
  size_t   out_len = 0;
  EXPECT_EQ(xWsDeflateDecompressLimited(ctx, comp, comp_len, &out, &out_len, 4096), -2);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  free(comp);
  free(input);
  xWsDeflateDestroy(ctx);
}

TEST(WsDeflateLimit, ZeroLimitAllowsOnlyEmptyOutput) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(1);
  ASSERT_NE(ctx, nullptr);

  size_t   empty_len = 0;
  uint8_t *empty     = ws_test_deflate_compress(ctx, nullptr, 0, &empty_len);
  ASSERT_NE(empty, nullptr);

  uint8_t *out     = reinterpret_cast<uint8_t *>(1);
  size_t   out_len = 99;
  EXPECT_EQ(xWsDeflateDecompressLimited(ctx, empty, empty_len, &out, &out_len, 0), 0);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  uint8_t  input    = 'A';
  size_t   comp_len = 0;
  uint8_t *comp     = ws_test_deflate_compress(ctx, &input, 1, &comp_len);
  ASSERT_NE(comp, nullptr);

  out     = reinterpret_cast<uint8_t *>(1);
  out_len = 99;
  EXPECT_EQ(xWsDeflateDecompressLimited(ctx, comp, comp_len, &out, &out_len, 0), -2);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  free(comp);
  free(empty);
  xWsDeflateDestroy(ctx);
}

TEST(WsDeflateLimit, RejectsInputLengthOverflow) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(1);
  ASSERT_NE(ctx, nullptr);

  uint8_t  byte    = 0;
  uint8_t *out     = reinterpret_cast<uint8_t *>(1);
  size_t   out_len = 99;
  EXPECT_EQ(xWsDeflateDecompressLimited(ctx, &byte, static_cast<size_t>(-1), &out, &out_len, 1024),
            -1);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  xWsDeflateDestroy(ctx);
}

TEST(WsDeflateCompatibility, LegacyDecompressContractUnchanged) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(1);
  ASSERT_NE(ctx, nullptr);

  size_t   len   = 3000;
  uint8_t *input = static_cast<uint8_t *>(malloc(len));
  ASSERT_NE(input, nullptr);
  memset(input, 'A', len);

  size_t   comp_len = 0;
  uint8_t *comp     = ws_test_deflate_compress(ctx, input, len, &comp_len);
  ASSERT_NE(comp, nullptr);

  uint8_t *out     = nullptr;
  size_t   out_len = 0;
  ASSERT_EQ(xWsDeflateDecompress(ctx, comp, comp_len, &out, &out_len), 0);
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out_len, len);
  EXPECT_EQ(memcmp(out, input, len), 0);
  free(out);

  size_t   empty_len = 0;
  uint8_t *empty     = ws_test_deflate_compress(ctx, nullptr, 0, &empty_len);
  ASSERT_NE(empty, nullptr);

  out     = nullptr;
  out_len = 99;
  ASSERT_EQ(xWsDeflateDecompress(ctx, empty, empty_len, &out, &out_len), 0);
  EXPECT_EQ(out_len, 0u);
  free(out);

  const uint8_t garbage[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  out                     = nullptr;
  out_len                 = 0;
  EXPECT_EQ(xWsDeflateDecompress(ctx, garbage, sizeof(garbage), &out, &out_len), -1);
  EXPECT_EQ(out, nullptr);
  EXPECT_EQ(out_len, 0u);

  free(empty);
  free(comp);
  free(input);
  xWsDeflateDestroy(ctx);
}

TEST(WsDeflateLimit, SupportsSequentialContextTakeover) {
  xWsDeflateCtx *ctx = ws_test_deflate_create(0);
  ASSERT_NE(ctx, nullptr);

  size_t   first_len = 1024;
  uint8_t *first     = static_cast<uint8_t *>(malloc(first_len));
  ASSERT_NE(first, nullptr);
  memset(first, 'A', first_len);

  size_t   second_len = 2048;
  uint8_t *second     = static_cast<uint8_t *>(malloc(second_len));
  ASSERT_NE(second, nullptr);
  memset(second, 'B', second_len);

  size_t   first_comp_len = 0;
  uint8_t *first_comp     = ws_test_deflate_compress(ctx, first, first_len, &first_comp_len);
  ASSERT_NE(first_comp, nullptr);

  size_t   second_comp_len = 0;
  uint8_t *second_comp     = ws_test_deflate_compress(ctx, second, second_len, &second_comp_len);
  ASSERT_NE(second_comp, nullptr);

  uint8_t *out     = nullptr;
  size_t   out_len = 0;
  ASSERT_EQ(xWsDeflateDecompressLimited(ctx, first_comp, first_comp_len, &out, &out_len, first_len),
            0);
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out_len, first_len);
  EXPECT_EQ(memcmp(out, first, first_len), 0);
  free(out);

  out     = nullptr;
  out_len = 0;
  ASSERT_EQ(
    xWsDeflateDecompressLimited(ctx, second_comp, second_comp_len, &out, &out_len, second_len), 0);
  ASSERT_NE(out, nullptr);
  EXPECT_EQ(out_len, second_len);
  EXPECT_EQ(memcmp(out, second, second_len), 0);
  free(out);

  free(second_comp);
  free(first_comp);
  free(second);
  free(first);
  xWsDeflateDestroy(ctx);
}
#endif /* XHTTP_WS_DEFLATE */
