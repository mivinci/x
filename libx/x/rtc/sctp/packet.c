/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <string.h>

static uint32_t xRtcSctpCrcContinue(uint32_t crc, const uint8_t *data, size_t size) {
  /* Reflected Castagnoli polynomial, four bits per lookup. */
  static const uint32_t table[16] = {0x00000000U, 0x105ec76fU, 0x20bd8edeU, 0x30e349b1U,
                                     0x417b1dbcU, 0x5125dad3U, 0x61c69362U, 0x7198540dU,
                                     0x82f63b78U, 0x92a8fc17U, 0xa24bb5a6U, 0xb21572c9U,
                                     0xc38d26c4U, 0xd3d3e1abU, 0xe330a81aU, 0xf36e6f75U};
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    crc = (crc >> 4) ^ table[crc & 15U];
    crc = (crc >> 4) ^ table[crc & 15U];
  }
  return crc;
}

uint32_t xRtcSctpCrc32c(const uint8_t *data, size_t size) {
  return ~xRtcSctpCrcContinue(UINT32_MAX, data, size);
}

xErrno xRtcSctpPacketParse(XRtcSctpPacket *packet, const uint8_t *data, size_t size) {
  if (!packet || !data || size < 16 || size > UINT16_MAX || (size & 3U)) return xErrno_InvalidArg;
  const uint8_t zeros[4] = {0};
  uint32_t      crc      = xRtcSctpCrcContinue(UINT32_MAX, data, 8);
  crc                    = xRtcSctpCrcContinue(crc, zeros, sizeof(zeros));
  crc                    = xRtcSctpCrcContinue(crc, data + 12, size - 12);
  uint32_t expected      = ~crc;
  uint32_t wire          = xRtcSctpGet32Le(data + 8);
  if (wire != expected) return xErrno_InvalidArg;
  packet->data             = data;
  packet->size             = size;
  packet->source_port      = xRtcSctpGet16(data);
  packet->destination_port = xRtcSctpGet16(data + 2);
  packet->verification_tag = xRtcSctpGet32(data + 4);
  if (!packet->source_port || !packet->destination_port) return xErrno_InvalidArg;

  /* Validate framing before a bundled chunk can change association state. */
  XRtcSctpChunkIter iter;
  XRtcSctpChunk     chunk;
  xRtcSctpChunkIterInit(&iter, packet);
  while (iter.offset < size) {
    bool first = iter.offset == XRTC_SCTP_PACKET_HEADER;
    if (xRtcSctpChunkIterNext(&iter, &chunk)) return xErrno_InvalidArg;
    if ((chunk.type == XRTC_SCTP_CHUNK_INIT || chunk.type == XRTC_SCTP_CHUNK_INIT_ACK ||
         chunk.type == XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE) &&
        (!first || iter.offset != size))
      return xErrno_InvalidArg;
    if (chunk.type == XRTC_SCTP_CHUNK_COOKIE_ECHO && !first) return xErrno_InvalidArg;
  }
  return xErrno_Ok;
}

xErrno xRtcSctpChunkIterInit(XRtcSctpChunkIter *iter, const XRtcSctpPacket *packet) {
  if (!iter || !packet || !packet->data || packet->size < XRTC_SCTP_PACKET_HEADER)
    return xErrno_InvalidArg;
  iter->packet = packet;
  iter->offset = XRTC_SCTP_PACKET_HEADER;
  return xErrno_Ok;
}

xErrno xRtcSctpChunkIterNext(XRtcSctpChunkIter *iter, XRtcSctpChunk *out) {
  if (!iter || !out || !iter->packet) return xErrno_InvalidArg;
  if (iter->offset == iter->packet->size) return xErrno_Again;
  if (iter->offset > iter->packet->size || iter->packet->size - iter->offset < 4)
    return xErrno_InvalidArg;
  const uint8_t *data   = iter->packet->data + iter->offset;
  uint16_t       length = xRtcSctpGet16(data + 2);
  if (length < XRTC_SCTP_CHUNK_HEADER || (size_t)length > iter->packet->size - iter->offset)
    return xErrno_InvalidArg;
  size_t padded = xRtcSctpPad4(length);
  if (padded > iter->packet->size - iter->offset) return xErrno_InvalidArg;
  out->type       = data[0];
  out->flags      = data[1];
  out->length     = length;
  out->value      = data + XRTC_SCTP_CHUNK_HEADER;
  out->value_size = length - XRTC_SCTP_CHUNK_HEADER;
  iter->offset += padded;
  return xErrno_Ok;
}

void xRtcSctpPacketBegin(XRtcSctpPacketWriter *writer, uint8_t *data, size_t capacity,
                         uint16_t source_port, uint16_t destination_port,
                         uint32_t verification_tag) {
  memset(writer, 0, sizeof(*writer));
  writer->data             = data;
  writer->capacity         = capacity;
  writer->source_port      = source_port;
  writer->destination_port = destination_port;
  writer->verification_tag = verification_tag;
  if (!data || capacity < XRTC_SCTP_PACKET_HEADER) return;
  writer->size = XRTC_SCTP_PACKET_HEADER;
  memset(data, 0, XRTC_SCTP_PACKET_HEADER);
  xRtcSctpPut16(data, source_port);
  xRtcSctpPut16(data + 2, destination_port);
  xRtcSctpPut32(data + 4, verification_tag);
}

uint8_t *sctpReserve(XRtcSctpPacketWriter *writer, uint8_t type, uint8_t flags, size_t size) {
  if (!writer || !writer->data || writer->size < XRTC_SCTP_PACKET_HEADER ||
      writer->size > writer->capacity || size > UINT16_MAX - XRTC_SCTP_CHUNK_HEADER)
    return NULL;
  size_t length = XRTC_SCTP_CHUNK_HEADER + size;
  size_t padded = xRtcSctpPad4(length);
  if (padded > writer->capacity - writer->size) return NULL;
  uint8_t *at = writer->data + writer->size;
  at[0]       = type;
  at[1]       = flags;
  xRtcSctpPut16(at + 2, (uint16_t)length);
  memset(at + length, 0, padded - length);
  writer->size += padded;
  return at + XRTC_SCTP_CHUNK_HEADER;
}

xErrno xRtcSctpPacketChunk(XRtcSctpPacketWriter *writer, uint8_t type, uint8_t flags,
                           const uint8_t *value, size_t size) {
  if (!writer || (!value && size) || size > UINT16_MAX - XRTC_SCTP_CHUNK_HEADER)
    return xErrno_InvalidArg;
  uint8_t *at = sctpReserve(writer, type, flags, size);
  if (!at) return xErrno_NoMemory;
  if (size) memcpy(at, value, size);
  return xErrno_Ok;
}

xErrno xRtcSctpPacketFinish(XRtcSctpPacketWriter *writer) {
  if (!writer || !writer->data || writer->size < 16 || writer->size > writer->capacity)
    return xErrno_InvalidArg;
  xRtcSctpPut32Le(writer->data + 8, 0);
  xRtcSctpPut32Le(writer->data + 8, xRtcSctpCrc32c(writer->data, writer->size));
  return xErrno_Ok;
}
