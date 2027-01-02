/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XUTP_UTP_H
#define XUTP_UTP_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/error.h>

/** One BEP 29 v1 stream. Serialize calls per socket, using nondecreasing
 * monotonic nanosecond timestamps. The host owns UDP, peer address matching
 * and the random connection ID and initial sequence number. */
XDEF_HANDLE(xUtpSocket);

XDEF_ENUM(xUtpState){
  xUtpState_Connecting, xUtpState_Connected, xUtpState_Closing, xUtpState_Closed, xUtpState_Failed,
};

XDEF_STRUCT(xUtpConfig) {
  uint32_t send_bytes;
  uint32_t receive_bytes;
  uint16_t max_payload;
  uint16_t initial_sequence;
  uint16_t connection_id;
};

XDEF_STRUCT(xUtpPacket) {
  uint16_t receive_id; /**< Demultiplex by source address and this ID. */
  bool     syn;
};

XDEF_STRUCT(xUtpWrite) {
  const uint8_t *data;
  size_t         len;
};

XDEF_STRUCT(xUtpStats) {
  xUtpState state;
  xErrno    error;
  uint16_t  receive_id;
  uint32_t  congestion_window;
  uint32_t  in_flight;
  uint32_t  queued;
  uint32_t  readable;
  uint32_t  retransmits;
  uint32_t  remote_window;
  uint64_t  rtt_ns;
  bool      eof;
  bool      writable;
};

XCAPI(void)   xUtpConfigInit(xUtpConfig *config);
XCAPI(xErrno) xUtpInspect(const uint8_t *data, size_t len, xUtpPacket *out);
XCAPI(xErrno) xUtpConnect(const xUtpConfig *config, uint64_t now_ns, xUtpSocket *out);
XCAPI(xErrno) xUtpAccept(const xUtpConfig *config, uint64_t now_ns, const uint8_t *syn, size_t len,
                         xUtpSocket *out);
XCAPI(xErrno) xUtpHandleDatagram(xUtpSocket socket, uint64_t now_ns, const uint8_t *data,
                                 size_t len);
/** Copy an accepted prefix. Again means the bounded queue is full or the
 * handshake is pending. Delivery is acknowledged separately by the remote. */
XCAPI(xErrno) xUtpSend(xUtpSocket socket, const uint8_t *src, size_t len, size_t *accepted);
/** Copy contiguous bytes. A successful zero-byte read with a nonzero capacity
 * denotes peer EOF. Again means more datagrams are required. */
XCAPI(xErrno) xUtpRead(xUtpSocket socket, uint8_t *dst, size_t len, size_t *received);
/** Borrow one complete datagram until the paired result. On Again, retry
 * poll only after the UDP socket becomes writable. */
XCAPI(xErrno) xUtpPollWrite(xUtpSocket socket, uint64_t now_ns, xUtpWrite *out);
XCAPI(xErrno) xUtpHandleWriteResult(xUtpSocket socket, uint64_t now_ns, xErrno status);
XCAPI(xErrno) xUtpPollTimeout(xUtpSocket socket, uint64_t *deadline_ns);
XCAPI(xErrno) xUtpHandleTimeout(xUtpSocket socket, uint64_t now_ns);
XCAPI(xErrno) xUtpGetStats(xUtpSocket socket, xUtpStats *out);
/** Queue FIN after admitted data. Keep driving until Closed or Failed. */
XCAPI(xErrno) xUtpClose(xUtpSocket socket);
XCAPI(void)   xUtpDestroy(xUtpSocket socket);

#endif // XUTP_UTP_H
