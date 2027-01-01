/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <string.h>

xErrno sctpParamNext(const uint8_t *data, size_t total, size_t *offset, uint16_t *type,
                     const uint8_t **value, size_t *value_size) {
  if (*offset == total) return xErrno_Again;
  if (*offset > total || total - *offset < 4) return xErrno_InvalidArg;
  const uint8_t *at     = data + *offset;
  uint16_t       length = xRtcSctpGet16(at + 2);
  if (length < 4 || (size_t)length > total - *offset) return xErrno_InvalidArg;
  /* The final parameter's alignment bytes belong to the chunk padding. */
  size_t padded = length == total - *offset ? length : xRtcSctpPad4(length);
  if (padded > total - *offset) return xErrno_InvalidArg;
  *type       = xRtcSctpGet16(at);
  *value      = at + 4;
  *value_size = length - 4;
  *offset += padded;
  return xErrno_Ok;
}

xErrno xRtcSctpInitParse(XRtcSctpInit *out, const XRtcSctpChunk *chunk) {
  if (!out || !chunk ||
      (chunk->type != XRTC_SCTP_CHUNK_INIT && chunk->type != XRTC_SCTP_CHUNK_INIT_ACK))
    return xErrno_InvalidArg;
  if (chunk->flags != 0 || chunk->value_size < XRTC_SCTP_INIT_BODY) return xErrno_InvalidArg;
  memset(out, 0, sizeof(*out));
  const uint8_t *data   = chunk->value;
  out->initiate_tag     = xRtcSctpGet32(data);
  out->rwnd             = xRtcSctpGet32(data + 4);
  out->outbound_streams = xRtcSctpGet16(data + 8);
  out->inbound_streams  = xRtcSctpGet16(data + 10);
  out->initial_tsn      = xRtcSctpGet32(data + 12);
  if (out->initiate_tag == 0 || out->rwnd < 1500 || out->outbound_streams == 0 ||
      out->inbound_streams == 0)
    return xErrno_InvalidArg;
  size_t         offset     = XRTC_SCTP_INIT_BODY;
  uint16_t       type       = 0;
  const uint8_t *value      = NULL;
  size_t         value_size = 0;
  for (;;) {
    xErrno err = sctpParamNext(data, chunk->value_size, &offset, &type, &value, &value_size);
    if (err == xErrno_Again) break;
    if (err) return err;
    if (type == 7) {
      if (chunk->type != XRTC_SCTP_CHUNK_INIT_ACK || out->has_cookie || value_size == 0)
        return xErrno_InvalidArg;
      out->has_cookie  = true;
      out->cookie      = value;
      out->cookie_size = value_size;
    } else if (type == XRTC_SCTP_PARAM_FORWARD_TSN) {
      if (value_size != 0) return xErrno_InvalidArg;
      out->forward_tsn = true;
    } else if (type == XRTC_SCTP_PARAM_SUPPORTED_EXT) {
      if (value_size == 0) return xErrno_InvalidArg;
      for (size_t i = 0; i < value_size; i++) {
        if (value[i] == XRTC_SCTP_CHUNK_RECONFIG) out->reconfig = true;
        if (value[i] == XRTC_SCTP_CHUNK_FORWARD_TSN) out->forward_tsn = true;
      }
    }
  }
  if (chunk->type == XRTC_SCTP_CHUNK_INIT_ACK && !out->has_cookie) return xErrno_InvalidArg;
  return xErrno_Ok;
}

xErrno xRtcSctpSackParse(XRtcSctpSack *out, const XRtcSctpChunk *chunk) {
  if (!out || !chunk || chunk->type != XRTC_SCTP_CHUNK_SACK || chunk->flags != 0 ||
      chunk->value_size < XRTC_SCTP_SACK_BODY)
    return xErrno_InvalidArg;
  memset(out, 0, sizeof(*out));
  const uint8_t *data  = chunk->value;
  out->cumulative_tsn  = xRtcSctpGet32(data);
  out->rwnd            = xRtcSctpGet32(data + 4);
  out->gap_count       = xRtcSctpGet16(data + 8);
  out->duplicate_count = xRtcSctpGet16(data + 10);
  size_t needed =
    XRTC_SCTP_SACK_BODY + (size_t)out->gap_count * 4U + (size_t)out->duplicate_count * 4U;
  if (needed != chunk->value_size) return xErrno_InvalidArg;
  out->gaps           = data + XRTC_SCTP_SACK_BODY;
  out->gaps_size      = (size_t)out->gap_count * 4U;
  out->duplicates     = data + XRTC_SCTP_SACK_BODY + out->gaps_size;
  out->duplicate_size = (size_t)out->duplicate_count * 4U;
  for (size_t i = 0; i < out->gap_count; i++) {
    uint16_t start = xRtcSctpGet16(out->gaps + i * 4);
    uint16_t end   = xRtcSctpGet16(out->gaps + i * 4 + 2);
    if (start == 0 || end < start) return xErrno_InvalidArg;
    if (i > 0) {
      uint16_t previous_end = xRtcSctpGet16(out->gaps + (i - 1) * 4 + 2);
      if (start <= previous_end) return xErrno_InvalidArg;
    }
  }
  return xErrno_Ok;
}

xErrno xRtcSctpInitWrite(XRtcSctpPacketWriter *writer, const XRtcSctpInit *init, bool ack,
                         const uint8_t *cookie, size_t cookie_size) {
  if (!init || !init->initiate_tag || !init->outbound_streams || !init->inbound_streams ||
      (ack && (!cookie || !cookie_size || cookie_size > XRTC_SCTP_COOKIE_SIZE)))
    return xErrno_InvalidArg;
  size_t   padded = ack ? xRtcSctpPad4(4 + cookie_size) : 0;
  size_t   size   = XRTC_SCTP_INIT_BODY + padded + 10;
  uint8_t *body =
    sctpReserve(writer, ack ? XRTC_SCTP_CHUNK_INIT_ACK : XRTC_SCTP_CHUNK_INIT, 0, size);
  if (!body) return xErrno_NoMemory;
  xRtcSctpPut32(body, init->initiate_tag);
  xRtcSctpPut32(body + 4, init->rwnd);
  xRtcSctpPut16(body + 8, init->outbound_streams);
  xRtcSctpPut16(body + 10, init->inbound_streams);
  xRtcSctpPut32(body + 12, init->initial_tsn);
  body += XRTC_SCTP_INIT_BODY;
  if (ack) {
    xRtcSctpPut16(body, 7);
    xRtcSctpPut16(body + 2, (uint16_t)(4 + cookie_size));
    memcpy(body + 4, cookie, cookie_size);
    memset(body + 4 + cookie_size, 0, padded - 4 - cookie_size);
    body += padded;
  }
  xRtcSctpPut16(body, XRTC_SCTP_PARAM_FORWARD_TSN);
  xRtcSctpPut16(body + 2, 4);
  xRtcSctpPut16(body + 4, XRTC_SCTP_PARAM_SUPPORTED_EXT);
  xRtcSctpPut16(body + 6, 6);
  body[8] = XRTC_SCTP_CHUNK_RECONFIG;
  body[9] = XRTC_SCTP_CHUNK_FORWARD_TSN;
  return xErrno_Ok;
}

xErrno xRtcSctpSackWrite(XRtcSctpPacketWriter *writer, uint32_t cumulative_tsn, uint32_t rwnd,
                         const uint16_t *gaps, size_t gap_count, const uint32_t *duplicates,
                         size_t duplicate_count) {
  if (gap_count > XRTC_SCTP_MAX_GAP_BLOCKS || (gap_count && !gaps) ||
      duplicate_count > XRTC_SCTP_MAX_DUPLICATES || (duplicate_count && !duplicates))
    return xErrno_InvalidArg;
  size_t   size = XRTC_SCTP_SACK_BODY + 4 * (gap_count + duplicate_count);
  uint8_t *body = sctpReserve(writer, XRTC_SCTP_CHUNK_SACK, 0, size);
  if (!body) return xErrno_NoMemory;
  xRtcSctpPut32(body, cumulative_tsn);
  xRtcSctpPut32(body + 4, rwnd);
  xRtcSctpPut16(body + 8, (uint16_t)gap_count);
  xRtcSctpPut16(body + 10, (uint16_t)duplicate_count);
  body += XRTC_SCTP_SACK_BODY;
  for (size_t i = 0; i < 2 * gap_count; ++i)
    xRtcSctpPut16(body + 2 * i, gaps[i]);
  body += 4 * gap_count;
  for (size_t i = 0; i < duplicate_count; ++i)
    xRtcSctpPut32(body + 4 * i, duplicates[i]);
  return xErrno_Ok;
}

xErrno xRtcSctpDataWrite(XRtcSctpPacketWriter *writer, uint32_t tsn, uint16_t stream, uint16_t ssn,
                         uint32_t ppid, uint8_t flags, const uint8_t *data, size_t size) {
  if (!writer || (!data && size) ||
      size > UINT16_MAX - XRTC_SCTP_DATA_BODY - XRTC_SCTP_CHUNK_HEADER)
    return xErrno_InvalidArg;
  uint8_t *body = sctpReserve(writer, XRTC_SCTP_CHUNK_DATA, flags, XRTC_SCTP_DATA_BODY + size);
  if (!body) return xErrno_NoMemory;
  xRtcSctpPut32(body, tsn);
  xRtcSctpPut16(body + 4, stream);
  xRtcSctpPut16(body + 6, ssn);
  xRtcSctpPut32(body + 8, ppid);
  if (size) memcpy(body + XRTC_SCTP_DATA_BODY, data, size);
  return xErrno_Ok;
}

xErrno xRtcSctpForwardTsnWrite(XRtcSctpPacketWriter *writer, uint32_t cumulative_tsn,
                               const uint16_t *streams, const uint16_t *ssns, size_t count) {
  if (count > (UINT16_MAX - 8U) / 4 || (count && (!streams || !ssns))) return xErrno_InvalidArg;
  uint8_t *body = sctpReserve(writer, XRTC_SCTP_CHUNK_FORWARD_TSN, 0, 4 + count * 4);
  if (!body) return xErrno_NoMemory;
  xRtcSctpPut32(body, cumulative_tsn);
  for (size_t i = 0; i < count; ++i) {
    xRtcSctpPut16(body + 4 + i * 4, streams[i]);
    xRtcSctpPut16(body + 6 + i * 4, ssns[i]);
  }
  return xErrno_Ok;
}
