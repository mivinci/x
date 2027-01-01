/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_DTLS_BACKEND_PRIVATE_H
#define XRTC_DTLS_BACKEND_PRIVATE_H

#include "dtls_private.h"

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/* DTLS 1.2 header, explicit GCM nonce and authentication tag. */
#define XRTC_DTLS_RECORD_OVERHEAD 37
#define XRTC_DTLS_MS              UINT64_C(1000000)

XCAPI_INLINE(uint64_t) xRtcDtlsAfter(uint64_t now, uint64_t delay) {
  return delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
}

typedef struct DtlsPacket {
  struct DtlsPacket *next;
  size_t             size;
  uint8_t            data[];
} DtlsPacket;

typedef struct {
  DtlsPacket *first;
  DtlsPacket *last;
  size_t      count;
  size_t      capacity;
} DtlsQueue;

XCAPI_LOCAL(xErrno) xRtcDtlsPush(DtlsQueue *queue, const uint8_t *data, size_t size);
XCAPI_LOCAL(DtlsPacket *) xRtcDtlsPop(DtlsQueue *queue);
XCAPI_LOCAL(void) xRtcDtlsClear(DtlsQueue *queue);

typedef struct xRtcDtlsBackend_  *xRtcDtlsBackend;
typedef struct xRtcDtlsBackendOps xRtcDtlsBackendOps;

typedef struct {
  xRtcDtlsRole role;
  size_t       max_datagram_size;
  uint64_t     now_ns;
  size_t       queue_capacity;
} xRtcDtlsBackendConfig;

/* One callback context per association. Input is a single complete datagram.
 * Output and plaintext are disjoint, including while waiting for SDP. */
struct xRtcDtlsBackend_ {
  const xRtcDtlsBackendOps *ops;
  void                     *handle;
  xRtcDtlsRole              role;
  xRtcDtlsFingerprint       local;
  size_t                    mtu;
  uint64_t                  now_ns;
  uint64_t                  deadline_ns;
  bool                      timer_active;
  bool                      started;
  bool                      handshake_done;
  bool                      peer_closed;
  bool                      suspended;
  bool                      writing;
  xErrno                    error;
  uint8_t                   input[XRTC_DTLS_PACKET_MAX];
  size_t                    input_size;
  uint8_t                   plaintext[XRTC_DTLS_PACKET_MAX];
  size_t                    plaintext_size;
  size_t                    output_limit;
  DtlsQueue                 output;
  DtlsPacket               *emitted;
};

/* Create only the identity. Bind the protocol role when the handshake starts.
 * Handshake, write, read and close return Again on library WANT_READ/WRITE.
 * A blocked write is always retried with the same owned plaintext address. */
struct xRtcDtlsBackendOps {
  const char *name;
  xErrno (*create)(xRtcDtlsBackend backend);
  void (*reset)(xRtcDtlsBackend backend);
  void (*destroy)(xRtcDtlsBackend backend);
  xErrno (*start)(xRtcDtlsBackend backend);
  xErrno (*handshake)(xRtcDtlsBackend backend);
  xErrno (*write)(xRtcDtlsBackend backend, const uint8_t *data, size_t size);
  xErrno (*read)(xRtcDtlsBackend backend);
  xErrno (*set_mtu)(xRtcDtlsBackend backend, size_t mtu);
  xErrno (*timeout)(xRtcDtlsBackend backend);
  xErrno (*close)(xRtcDtlsBackend backend);
  xErrno (*peer_certificate)(xRtcDtlsBackend backend, const uint8_t **data, size_t *size);
  bool (*digest)(const uint8_t *data, size_t size, uint8_t digest[32]);
  size_t (*overhead)(xRtcDtlsBackend backend);
};

/* Shared datagram transport for the two libraries' nonblocking callbacks. */
XCAPI_LOCAL(xErrno) xRtcDtlsBackendSend(xRtcDtlsBackend backend, const uint8_t *data, size_t size);
XCAPI_LOCAL(int) xRtcDtlsBackendReceive(xRtcDtlsBackend backend, uint8_t *data, size_t capacity);

/** Exactly one backend is compiled into xrtc: XRTC_TLS_OPENSSL or XRTC_TLS_MBEDTLS. */
XCAPI_LOCAL(xErrno)
xRtcDtlsBackendCreate(const xRtcDtlsBackendConfig *config, void *owner, xRtcDtlsBackend *out);
XCAPI_LOCAL(void)
xRtcDtlsBackendReset(xRtcDtlsBackend backend, const xRtcDtlsBackendConfig *config);
XCAPI_LOCAL(void) xRtcDtlsBackendDestroy(xRtcDtlsBackend backend);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendSetRole(xRtcDtlsBackend backend, xRtcDtlsRole role);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendHandshake(xRtcDtlsBackend backend, uint64_t now_ns);
XCAPI_LOCAL(void) xRtcDtlsBackendSetClock(xRtcDtlsBackend backend, uint64_t now_ns);
XCAPI_LOCAL(void) xRtcDtlsBackendSetSuspended(xRtcDtlsBackend backend, bool suspended);
XCAPI_LOCAL(xErrno)
xRtcDtlsBackendRead(xRtcDtlsBackend backend, uint64_t now_ns, const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendPollWrite(xRtcDtlsBackend backend, xRtcDtlsPacket *out);
XCAPI_LOCAL(xErrno)
xRtcDtlsBackendWrite(xRtcDtlsBackend backend, uint64_t now_ns, const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendPollRead(xRtcDtlsBackend backend, xRtcDtlsPacket *out);
XCAPI_LOCAL(xErrno)
xRtcDtlsBackendSetMtu(xRtcDtlsBackend backend, uint64_t now_ns, size_t max_datagram_size);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendPollTimeout(xRtcDtlsBackend backend, uint64_t *deadline_ns);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendHandleTimeout(xRtcDtlsBackend backend, uint64_t now_ns);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendClose(xRtcDtlsBackend backend, uint64_t now_ns);
XCAPI_LOCAL(bool) xRtcDtlsBackendAuthenticated(xRtcDtlsBackend backend);
XCAPI_LOCAL(bool) xRtcDtlsBackendPeerClosed(xRtcDtlsBackend backend);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendLastError(xRtcDtlsBackend backend);
XCAPI_LOCAL(xErrno) xRtcDtlsBackendPeerFingerprint(xRtcDtlsBackend backend, uint8_t digest[32]);
XCAPI_LOCAL(xErrno)
xRtcDtlsBackendPeerCertificate(xRtcDtlsBackend backend, const uint8_t **data, size_t *size);
XCAPI_LOCAL(const xRtcDtlsFingerprint *) xRtcDtlsBackendLocalFingerprint(xRtcDtlsBackend backend);
XCAPI_LOCAL(size_t) xRtcDtlsBackendOverhead(xRtcDtlsBackend backend);
XCAPI_LOCAL(const uint8_t *) xRtcDtlsBackendTakeOutput(xRtcDtlsBackend backend, size_t *size);
XCAPI_LOCAL(void) xRtcDtlsBackendTakeInput(xRtcDtlsBackend backend);
XCAPI_LOCAL(const char *) xRtcDtlsBackendName(xRtcDtlsBackend backend);
XCAPI_LOCAL(const xRtcDtlsBackendOps *) xRtcDtlsBackendSelectedOps(void);

#endif /* XRTC_DTLS_BACKEND_PRIVATE_H */
