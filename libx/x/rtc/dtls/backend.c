/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "backend_private.h"

#include <stdlib.h>
#include <string.h>

#if defined(XRTC_TLS_OPENSSL) && defined(XRTC_TLS_MBEDTLS)
#error "Only one DTLS backend may be compiled into a target."
#endif

/* OpenSSL can retransmit an entire flight synchronously from its event and
 * read APIs. Reserve bounded control space for the fragmented certificate,
 * key exchange, certificate request/verify, change cipher spec and Finished. */
#define DTLS_FLIGHT_RESERVE 8

xErrno xRtcDtlsPush(DtlsQueue *queue, const uint8_t *data, size_t size) {
  if (queue->count == queue->capacity) return xErrno_Again;
  if (!size || size > XRTC_DTLS_PACKET_MAX) return xErrno_InvalidArg;
  DtlsPacket *packet = malloc(sizeof(*packet) + size);
  if (!packet) return xErrno_NoMemory;
  packet->next = NULL;
  packet->size = size;
  memcpy(packet->data, data, size);
  if (queue->last)
    queue->last->next = packet;
  else
    queue->first = packet;
  queue->last = packet;
  ++queue->count;
  return xErrno_Ok;
}

DtlsPacket *xRtcDtlsPop(DtlsQueue *queue) {
  DtlsPacket *packet = queue->first;
  if (packet) {
    queue->first = packet->next;
    if (!queue->first) queue->last = NULL;
    --queue->count;
  }
  return packet;
}

void xRtcDtlsClear(DtlsQueue *queue) {
  while (queue->first)
    free(xRtcDtlsPop(queue));
}

xErrno xRtcDtlsBackendSend(xRtcDtlsBackend b, const uint8_t *data, size_t size) {
  if (size > b->mtu) {
    b->error = xErrno_InvalidArg;
    return b->error;
  }
  bool   full = b->writing && b->output.count >= b->output_limit;
  xErrno err  = b->suspended || full ? xErrno_Again : xRtcDtlsPush(&b->output, data, size);
  if (err == xErrno_Again)
    xRtcDtlsBackendSetSuspended(b, true);
  else if (err)
    b->error = err;
  return err;
}

int xRtcDtlsBackendReceive(xRtcDtlsBackend b, uint8_t *data, size_t capacity) {
  if (!b->input_size) return 0;
  if (b->input_size > capacity) {
    b->error = xErrno_InvalidArg;
    return -1;
  }
  size_t size = b->input_size;
  memcpy(data, b->input, size);
  b->input_size = 0;
  return (int)size;
}

static void backendInit(xRtcDtlsBackend b, const xRtcDtlsBackendConfig *config) {
  b->role            = config->role;
  b->mtu             = config->max_datagram_size;
  b->now_ns          = config->now_ns;
  b->output_limit    = config->queue_capacity ? config->queue_capacity : XRTC_DTLS_QUEUE_CAPACITY;
  b->output.capacity = b->output_limit + DTLS_FLIGHT_RESERVE;
}

xErrno xRtcDtlsBackendCreate(const xRtcDtlsBackendConfig *config, void *owner,
                             xRtcDtlsBackend *out) {
  (void)owner;
  if (!config || !out) return xErrno_InvalidArg;
  *out              = NULL;
  xRtcDtlsBackend b = calloc(1, sizeof(*b));
  if (!b) return xErrno_NoMemory;
  b->ops = xRtcDtlsBackendSelectedOps();
  backendInit(b, config);
  xErrno err = b->ops->create(b);
  if (err) {
    xRtcDtlsBackendDestroy(b);
    return err;
  }
  memcpy(b->local.algorithm, "sha-256", sizeof("sha-256"));
  *out = b;
  return xErrno_Ok;
}

static void backendClear(xRtcDtlsBackend b) {
  if (b->handle) b->ops->reset(b);
  xRtcDtlsClear(&b->output);
  free(b->emitted);
}

void xRtcDtlsBackendReset(xRtcDtlsBackend b, const xRtcDtlsBackendConfig *config) {
  backendClear(b);
  *b = (struct xRtcDtlsBackend_){.ops = b->ops, .handle = b->handle, .local = b->local};
  backendInit(b, config);
}

void xRtcDtlsBackendDestroy(xRtcDtlsBackend b) {
  if (!b) return;
  backendClear(b);
  if (b->handle) b->ops->destroy(b);
  free(b);
}

xErrno xRtcDtlsBackendSetRole(xRtcDtlsBackend b, xRtcDtlsRole role) {
  if (!b || (role != xRtcDtlsRole_Client && role != xRtcDtlsRole_Server)) return xErrno_InvalidArg;
  if (b->started) return xErrno_InvalidState;
  b->role = role;
  return xErrno_Ok;
}

void xRtcDtlsBackendSetClock(xRtcDtlsBackend b, uint64_t now_ns) {
  b->now_ns = now_ns;
}

void xRtcDtlsBackendSetSuspended(xRtcDtlsBackend b, bool suspended) {
  b->suspended = suspended;
}

xErrno xRtcDtlsBackendHandshake(xRtcDtlsBackend b, uint64_t now_ns) {
  b->now_ns = now_ns;
  if (b->handshake_done) return xErrno_Ok;
  if (!b->started) {
    xErrno err = b->ops->start(b);
    if (err) return err;
    b->started = true;
  }
  xErrno err = b->ops->handshake(b);
  /* A simultaneously expired mbedTLS timer can send a flight and yield
   * WANT_READ without consulting the datagram already in our receive slot. */
  if (err == xErrno_Again && b->input_size && !b->suspended && !b->peer_closed)
    err = b->ops->handshake(b);
  if (!err) {
    b->handshake_done = true;
    b->timer_active   = false;
  }
  return err;
}

xErrno xRtcDtlsBackendRead(xRtcDtlsBackend b, uint64_t now_ns, const uint8_t *data, size_t size) {
  if (!data || !size || size > sizeof(b->input)) return xErrno_InvalidArg;
  if (b->input_size) return xErrno_Again;
  b->now_ns = now_ns;
  memcpy(b->input, data, size);
  b->input_size = size;
  return xErrno_Ok;
}

xErrno xRtcDtlsBackendPollWrite(xRtcDtlsBackend b, xRtcDtlsPacket *out) {
  DtlsPacket *packet = b->output.first;
  if (!packet) return xErrno_Again;
  *out = (xRtcDtlsPacket){packet->data, packet->size};
  return xErrno_Ok;
}

const uint8_t *xRtcDtlsBackendTakeOutput(xRtcDtlsBackend b, size_t *size) {
  free(b->emitted);
  b->emitted = xRtcDtlsPop(&b->output);
  if (size) *size = b->emitted ? b->emitted->size : 0;
  return b->emitted ? b->emitted->data : NULL;
}

xErrno xRtcDtlsBackendWrite(xRtcDtlsBackend b, uint64_t now_ns, const uint8_t *data, size_t size) {
  b->now_ns = now_ns;
  if (!b->handshake_done) return xErrno_Again;
  b->writing = true;
  xErrno err = b->ops->write(b, data, size);
  b->writing = false;
  return err;
}

xErrno xRtcDtlsBackendPollRead(xRtcDtlsBackend b, xRtcDtlsPacket *out) {
  if (!b->handshake_done || b->peer_closed) return xErrno_Again;
  if (!b->plaintext_size) {
    xErrno err = b->ops->read(b);
    if (err) return err;
  }
  *out = (xRtcDtlsPacket){b->plaintext, b->plaintext_size};
  return xErrno_Ok;
}

void xRtcDtlsBackendTakeInput(xRtcDtlsBackend b) {
  b->plaintext_size = 0;
}

xErrno xRtcDtlsBackendSetMtu(xRtcDtlsBackend b, uint64_t now_ns, size_t mtu) {
  b->now_ns = now_ns;
  if (b->started) {
    xErrno err = b->ops->set_mtu(b, mtu);
    if (err) return err;
  }
  b->mtu = mtu;
  return xErrno_Ok;
}

xErrno xRtcDtlsBackendPollTimeout(xRtcDtlsBackend b, uint64_t *deadline_ns) {
  if (!b->timer_active || b->handshake_done || b->suspended) return xErrno_Again;
  *deadline_ns = b->deadline_ns;
  return xErrno_Ok;
}

xErrno xRtcDtlsBackendHandleTimeout(xRtcDtlsBackend b, uint64_t now_ns) {
  b->now_ns = now_ns;
  uint64_t deadline;
  if (xRtcDtlsBackendPollTimeout(b, &deadline) || now_ns < deadline) return xErrno_Ok;
  if (b->output.count >= b->output_limit) {
    xRtcDtlsBackendSetSuspended(b, true);
    return xErrno_Again;
  }
  if (b->ops->timeout) return b->ops->timeout(b);
  /* mbedTLS checks its timer callback inside the handshake. */
  return xRtcDtlsBackendHandshake(b, now_ns);
}

xErrno xRtcDtlsBackendClose(xRtcDtlsBackend b, uint64_t now_ns) {
  b->now_ns = now_ns;
  return b->handshake_done ? b->ops->close(b) : xErrno_Ok;
}

bool xRtcDtlsBackendAuthenticated(xRtcDtlsBackend b) {
  return b->handshake_done;
}

bool xRtcDtlsBackendPeerClosed(xRtcDtlsBackend b) {
  return b->peer_closed;
}

xErrno xRtcDtlsBackendLastError(xRtcDtlsBackend b) {
  return b->error;
}

xErrno xRtcDtlsBackendPeerCertificate(xRtcDtlsBackend b, const uint8_t **data, size_t *size) {
  if (!b->handshake_done) return xErrno_NotFound;
  return b->ops->peer_certificate(b, data, size);
}

xErrno xRtcDtlsBackendPeerFingerprint(xRtcDtlsBackend b, uint8_t digest[32]) {
  const uint8_t *der  = NULL;
  size_t         size = 0;
  xErrno         err  = xRtcDtlsBackendPeerCertificate(b, &der, &size);
  if (err) return err;
  if (!der || !size) return xErrno_NotFound;
  return b->ops->digest(der, size, digest) ? xErrno_Ok : xErrno_SysError;
}

const xRtcDtlsFingerprint *xRtcDtlsBackendLocalFingerprint(xRtcDtlsBackend b) {
  return &b->local;
}

size_t xRtcDtlsBackendOverhead(xRtcDtlsBackend b) {
  return b->handshake_done ? b->ops->overhead(b) : XRTC_DTLS_RECORD_OVERHEAD;
}

const char *xRtcDtlsBackendName(xRtcDtlsBackend b) {
  return b->ops->name;
}
