/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "backend_private.h"
#include "dtls_private.h"

#include <stdlib.h>
#include <string.h>

#define DTLS_MIN_MTU      256
#define DTLS_MAX_CAPACITY 1024

typedef struct {
  xRtcDtlsConfig      config;
  xRtcDtlsBackend     backend;
  xRtcDtlsState       state;
  uint64_t            handshake_deadline;
  uint64_t            path_generation;
  uint64_t            next_id;
  xRtcDtlsFingerprint remote[4];
  size_t              remote_count;
  uint8_t             peer[XRTC_DTLS_FINGERPRINT_SIZE];
  bool                have_peer;
  bool                closing;
  bool                read_blocked;
  DtlsQueue           plain_read;
  DtlsQueue           plain_write;
  DtlsPacket         *emitted;
  /* At most one authentication followed by one terminal transition. */
  xRtcDtlsEvent events[2];
  size_t        produced;
  size_t        consumed;
} Dtls;

static bool dtlsValidRole(xRtcDtlsRole role) {
  return role == xRtcDtlsRole_Client || role == xRtcDtlsRole_Server;
}

static bool dtlsValidMtu(size_t mtu) {
  return mtu >= DTLS_MIN_MTU && mtu <= XRTC_DTLS_PACKET_MAX;
}

static bool dtlsTerminal(const Dtls *d) {
  return d->state == xRtcDtlsState_Closed || d->state == xRtcDtlsState_Failed;
}

static void dtlsClear(Dtls *d) {
  xRtcDtlsClear(&d->plain_read);
  xRtcDtlsClear(&d->plain_write);
  free(d->emitted);
  d->emitted = NULL;
}

static void dtlsFail(Dtls *d, xErrno error, const char *reason) {
  if (dtlsTerminal(d)) return;
  d->state = xRtcDtlsState_Failed;
  dtlsClear(d);
  xRtcDtlsClear(&d->backend->output);
  d->events[d->produced++] = (xRtcDtlsEvent){xRtcDtlsEventKind_Failed, d->state, error, reason};
}

static bool dtlsProgress(Dtls *d, xErrno err, const char *reason) {
  xErrno transport = xRtcDtlsBackendLastError(d->backend);
  if (transport) err = transport;
  if (err && err != xErrno_Again) dtlsFail(d, err, reason);
  return err == xErrno_Ok;
}

/* The total deadline includes waiting for the committed remote description.
 * Check before consuming input, including a fingerprint arriving at expiry. */
static bool dtlsTime(Dtls *d, uint64_t now) {
  if (now < d->backend->now_ns) return false;
  xRtcDtlsBackendSetClock(d->backend, now);
  if (d->state == xRtcDtlsState_Connecting && now >= d->handshake_deadline)
    dtlsFail(d, xErrno_Timeout, "DTLS handshake deadline");
  return true;
}

static bool dtlsSha256(const char *name) {
  if ((name[0] != 's' && name[0] != 'S') || (name[1] != 'h' && name[1] != 'H') ||
      (name[2] != 'a' && name[2] != 'A'))
    return false;
  return memcmp(name + 3, "-256", 5) == 0 || memcmp(name + 3, "256", 4) == 0;
}

static void dtlsVerify(Dtls *d) {
  if (!d->have_peer || !d->remote_count) return;
  for (size_t i = 0; i < d->remote_count; ++i) {
    if (memcmp(d->remote[i].digest, d->peer, sizeof(d->peer)) != 0) continue;
    if (d->state != xRtcDtlsState_Connected) {
      d->state = xRtcDtlsState_Connected;
      d->events[d->produced++] =
        (xRtcDtlsEvent){xRtcDtlsEventKind_Authenticated, d->state, xErrno_Ok, NULL};
    }
    return;
  }
  dtlsFail(d, xErrno_InvalidArg, "DTLS peer fingerprint mismatch");
}

static xErrno dtlsFingerprints(Dtls *d, const xRtcDtlsInput *input) {
  size_t count = input->fingerprint_count;
  if (count > sizeof(d->remote) / sizeof(d->remote[0])) return xErrno_InvalidArg;
  if (!count) {
    dtlsFail(d, xErrno_InvalidArg, "missing DTLS peer fingerprint");
    return xErrno_Ok;
  }
  for (size_t i = 0; i < count; ++i) {
    if (!dtlsSha256(input->fingerprints[i].algorithm)) {
      dtlsFail(d, xErrno_NotSupported, "unsupported DTLS fingerprint algorithm");
      return xErrno_Ok;
    }
  }
  memcpy(d->remote, input->fingerprints, count * sizeof(d->remote[0]));
  d->remote_count = count;
  dtlsVerify(d);
  return xErrno_Ok;
}

static void dtlsShutdown(Dtls *d) {
  xRtcDtlsBackend b = d->backend;
  if (!b->handshake_done) xRtcDtlsClear(&b->output);
  if (b->output.count == b->output.capacity) {
    xRtcDtlsBackendSetSuspended(b, true);
    return;
  }
  if (!dtlsProgress(d, xRtcDtlsBackendClose(b, b->now_ns), "DTLS close_notify")) return;
  if (d->state != xRtcDtlsState_Connected) xRtcDtlsClear(&d->plain_read);
  d->state                 = xRtcDtlsState_Closed;
  const char *reason       = b->peer_closed ? "peer close_notify" : "local close";
  d->events[d->produced++] = (xRtcDtlsEvent){xRtcDtlsEventKind_Closed, d->state, xErrno_Ok, reason};
}

static void dtlsRead(Dtls *d) {
  xRtcDtlsBackend b = d->backend;
  d->read_blocked   = false;
  while (d->plain_read.count < d->plain_read.capacity) {
    xRtcDtlsPacket packet = {0};
    xErrno         err    = xRtcDtlsBackendPollRead(b, &packet);
    if (!dtlsProgress(d, err, "DTLS record read")) {
      d->read_blocked = b->suspended;
      return;
    }
    err = xRtcDtlsPush(&d->plain_read, packet.data, packet.size);
    xRtcDtlsBackendTakeInput(b);
    if (!dtlsProgress(d, err, "DTLS plaintext queue")) return;
  }
}

static void dtlsFlush(Dtls *d) {
  xRtcDtlsBackend b = d->backend;
  while (d->plain_write.first) {
    DtlsPacket *packet = d->plain_write.first;
    xErrno      err    = xRtcDtlsBackendWrite(b, b->now_ns, packet->data, packet->size);
    if (!dtlsProgress(d, err, "DTLS record write")) return;
    free(xRtcDtlsPop(&d->plain_write));
  }
  if (d->closing) dtlsShutdown(d);
}

static void dtlsDrive(Dtls *d) {
  xRtcDtlsBackend b = d->backend;
  if (dtlsTerminal(d) || d->state == xRtcDtlsState_New || b->suspended) return;
  if (!xRtcDtlsBackendAuthenticated(b)) {
    xErrno err = xRtcDtlsBackendHandshake(b, b->now_ns);
    if (!dtlsProgress(d, err, "DTLS handshake")) {
      if (b->peer_closed && !dtlsTerminal(d)) dtlsShutdown(d);
      return;
    }
  }
  if (!d->have_peer) {
    xErrno err = xRtcDtlsBackendPeerFingerprint(b, d->peer);
    if (!dtlsProgress(d, err, "missing DTLS peer certificate")) return;
    d->have_peer = true;
    dtlsVerify(d);
    if (dtlsTerminal(d)) return;
  }

  /* A WANT_WRITE from SSL_write must resume that exact operation first. */
  if (!d->read_blocked && d->plain_write.first) {
    dtlsFlush(d);
    if (dtlsTerminal(d) || d->plain_write.first || b->suspended) return;
  }
  if (!d->closing) dtlsRead(d);
  if (dtlsTerminal(d) || b->suspended) return;
  if (xRtcDtlsBackendPeerClosed(b)) d->closing = true;
  dtlsFlush(d);
}

static xRtcDtlsBackendConfig dtlsInit(Dtls *d, const xRtcDtlsConfig *config, uint64_t now) {
  d->config              = *config;
  d->state               = xRtcDtlsState_New;
  d->plain_read.capacity = d->plain_write.capacity = config->queue_capacity;
  return (xRtcDtlsBackendConfig){config->role, config->max_datagram_size, now,
                                 config->queue_capacity};
}

xErrno xRtcDtlsCreate(const xRtcDtlsConfig *config, uint64_t now_ns, xRtcDtls *out) {
  if (!out) return xErrno_InvalidArg;
  *out               = NULL;
  xRtcDtlsConfig cfg = config ? *config : (xRtcDtlsConfig){0};
  if (!cfg.max_datagram_size) cfg.max_datagram_size = XRTC_DTLS_MTU_DEFAULT;
  if (!cfg.handshake_timeout_ms) cfg.handshake_timeout_ms = XRTC_DTLS_HANDSHAKE_TIMEOUT_MS;
  if (!cfg.queue_capacity) cfg.queue_capacity = XRTC_DTLS_QUEUE_CAPACITY;
  if (!dtlsValidRole(cfg.role) || !dtlsValidMtu(cfg.max_datagram_size) ||
      cfg.queue_capacity > DTLS_MAX_CAPACITY)
    return xErrno_InvalidArg;
  Dtls *d = calloc(1, sizeof(*d));
  if (!d) return xErrno_NoMemory;
  xRtcDtlsBackendConfig backend = dtlsInit(d, &cfg, now_ns);
  xErrno                err     = xRtcDtlsBackendCreate(&backend, d, &d->backend);
  if (err) {
    free(d);
    return err;
  }
  *out = d;
  return xErrno_Ok;
}

xErrno xRtcDtlsLocalFingerprint(xRtcDtls dtls, xRtcDtlsFingerprint *out) {
  Dtls *d = dtls;
  if (!d || !out) return xErrno_InvalidArg;
  *out = *xRtcDtlsBackendLocalFingerprint(d->backend);
  return xErrno_Ok;
}

xErrno xRtcDtlsSetRole(xRtcDtls dtls, xRtcDtlsRole role) {
  Dtls *d = dtls;
  if (!d || !dtlsValidRole(role)) return xErrno_InvalidArg;
  if (d->state != xRtcDtlsState_New) return xErrno_InvalidState;
  return xRtcDtlsBackendSetRole(d->backend, role);
}

xErrno xRtcDtlsRestart(xRtcDtls dtls, uint64_t now_ns, xRtcDtlsRole role) {
  Dtls *d = dtls;
  if (!d || !dtlsValidRole(role) || now_ns < d->backend->now_ns) return xErrno_InvalidArg;
  xRtcDtlsConfig cfg            = d->config;
  cfg.role                      = role;
  Dtls                  fresh   = {.backend = d->backend};
  xRtcDtlsBackendConfig backend = dtlsInit(&fresh, &cfg, now_ns);
  xRtcDtlsBackendReset(d->backend, &backend);
  dtlsClear(d);
  *d = fresh;
  return xErrno_Ok;
}

xErrno xRtcDtlsStart(xRtcDtls dtls, uint64_t now_ns) {
  Dtls *d = dtls;
  if (!d || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (d->state != xRtcDtlsState_New) return xErrno_InvalidState;
  d->state              = xRtcDtlsState_Connecting;
  d->handshake_deadline = xRtcDtlsAfter(now_ns, d->config.handshake_timeout_ms * XRTC_DTLS_MS);
  dtlsDrive(d);
  return xErrno_Ok;
}

xErrno xRtcDtlsHandleEvent(xRtcDtls dtls, uint64_t now_ns, const xRtcDtlsInput *input) {
  Dtls *d = dtls;
  if (!d || !input || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (dtlsTerminal(d) || d->closing) return xErrno_InvalidState;
  xRtcDtlsBackend b = d->backend;
  switch (input->kind) {
  case xRtcDtlsInputKind_RemoteFingerprints:
    return dtlsFingerprints(d, input);
  case xRtcDtlsInputKind_SelectedMtu: {
    if (!input->path_generation) return xErrno_InvalidArg;
    if (input->path_generation < d->path_generation) return xErrno_Ok;
    size_t mtu = input->max_datagram_size;
    if (!dtlsValidMtu(mtu)) return xErrno_InvalidArg;
    if (mtu < b->mtu && (b->output.count || d->plain_write.count || b->suspended))
      return xErrno_Again;
    xErrno err = xRtcDtlsBackendSetMtu(b, now_ns, mtu);
    if (!err) d->path_generation = input->path_generation;
    return err;
  }
  case xRtcDtlsInputKind_Writable:
    if (input->path_generation && input->path_generation < d->path_generation) return xErrno_Ok;
    if (b->output.count < b->output_limit && (b->suspended || d->plain_write.first)) {
      xRtcDtlsBackendSetSuspended(b, false);
      dtlsDrive(d);
    }
    return xErrno_Ok;
  default:
    return xErrno_InvalidArg;
  }
}

xErrno xRtcDtlsHandleRead(xRtcDtls dtls, uint64_t now_ns, const uint8_t *data, size_t size) {
  Dtls *d = dtls;
  if (!d || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (d->state == xRtcDtlsState_New) return xErrno_InvalidState;
  if (dtlsTerminal(d) || d->closing || !size) return xErrno_Ok;
  if (!data || size > XRTC_DTLS_PACKET_MAX) return xErrno_InvalidArg;
  if (d->plain_read.count == d->plain_read.capacity) return xErrno_Again;
  xErrno err = xRtcDtlsBackendRead(d->backend, now_ns, data, size);
  if (err) return err;
  dtlsDrive(d);
  return xErrno_Ok;
}

xErrno xRtcDtlsHandleWrite(xRtcDtls dtls, uint64_t now_ns, const uint8_t *data, size_t size) {
  Dtls *d = dtls;
  if (!d || (!data && size) || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (dtlsTerminal(d) || d->closing) return xErrno_InvalidState;
  if (d->state != xRtcDtlsState_Connected) return xErrno_Again;
  if (!size) return xErrno_Ok;
  size_t limit;
  xErrno err = xRtcDtlsMaxPayload(d, &limit);
  if (err) return err;
  if (size > limit) return xErrno_InvalidArg;
  err = xRtcDtlsPush(&d->plain_write, data, size);
  if (err) return err;
  if (!d->backend->suspended) dtlsFlush(d);
  return xErrno_Ok;
}

xErrno xRtcDtlsPollWrite(xRtcDtls dtls, uint64_t now_ns, xRtcDtlsWrite *out) {
  Dtls *d = dtls;
  if (!d || !out || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  *out              = (xRtcDtlsWrite){0};
  xRtcDtlsBackend b = d->backend;
  xRtcDtlsPacket  packet;
  xErrno          err = xRtcDtlsBackendPollWrite(b, &packet);
  if (err) return err;
  out->id              = ++d->next_id;
  out->path_generation = d->path_generation;
  out->data            = packet.data;
  out->size            = packet.size;
  /* Transfer the queue node into the backend's borrowed-output slot. */
  (void)xRtcDtlsBackendTakeOutput(b, NULL);
  if (b->suspended) {
    xRtcDtlsBackendSetSuspended(b, false);
    dtlsDrive(d);
  }
  return xErrno_Ok;
}

xErrno xRtcDtlsPollRead(xRtcDtls dtls, xRtcDtlsPlaintext *out) {
  Dtls *d = dtls;
  if (!d || !out) return xErrno_InvalidArg;
  *out = (xRtcDtlsPlaintext){0};
  if (d->state != xRtcDtlsState_Connected && d->state != xRtcDtlsState_Closed) return xErrno_Again;
  /* At the previous high-water mark more records from the datagram may
   * still be buffered by TLS. Release a slot before asking for the next. */
  bool        full   = d->plain_read.count == d->plain_read.capacity;
  DtlsPacket *packet = xRtcDtlsPop(&d->plain_read);
  if (!packet) return xErrno_Again;
  if (full) dtlsDrive(d);
  free(d->emitted);
  d->emitted = packet;
  *out       = (xRtcDtlsPlaintext){packet->data, packet->size};
  return xErrno_Ok;
}

xErrno xRtcDtlsPollTimeout(xRtcDtls dtls, uint64_t *deadline_ns) {
  Dtls *d = dtls;
  if (!d || !deadline_ns) return xErrno_InvalidArg;
  if (d->state != xRtcDtlsState_Connecting) return xErrno_Again;
  uint64_t backend;
  *deadline_ns = d->handshake_deadline;
  if (xRtcDtlsBackendPollTimeout(d->backend, &backend) == xErrno_Ok && backend < *deadline_ns)
    *deadline_ns = backend;
  return xErrno_Ok;
}

xErrno xRtcDtlsHandleTimeout(xRtcDtls dtls, uint64_t now_ns) {
  Dtls *d = dtls;
  if (!d || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (d->state != xRtcDtlsState_Connecting) return xErrno_Ok;
  xErrno err = xRtcDtlsBackendHandleTimeout(d->backend, now_ns);
  dtlsProgress(d, err, "DTLS retransmission");
  if (d->backend->handshake_done && !d->have_peer) dtlsDrive(d);
  return xErrno_Ok;
}

xErrno xRtcDtlsPollEvent(xRtcDtls dtls, xRtcDtlsEvent *out) {
  Dtls *d = dtls;
  if (!d || !out) return xErrno_InvalidArg;
  if (d->consumed == d->produced) {
    *out = (xRtcDtlsEvent){0};
    return xErrno_Again;
  }
  *out = d->events[d->consumed++];
  return xErrno_Ok;
}

xErrno xRtcDtlsClose(xRtcDtls dtls, uint64_t now_ns) {
  Dtls *d = dtls;
  if (!d || !dtlsTime(d, now_ns)) return xErrno_InvalidArg;
  if (dtlsTerminal(d) || d->closing) return xErrno_Ok;
  d->closing = true;
  if (!d->backend->handshake_done) {
    dtlsShutdown(d);
  } else if (!d->backend->suspended) {
    dtlsFlush(d);
  }
  return xErrno_Ok;
}

xErrno xRtcDtlsStatus(xRtcDtls dtls, xRtcDtlsState *out) {
  Dtls *d = dtls;
  if (!d || !out) return xErrno_InvalidArg;
  *out = d->state;
  return xErrno_Ok;
}

xErrno xRtcDtlsMaxPayload(xRtcDtls dtls, size_t *out) {
  Dtls *d = dtls;
  if (!d || !out) return xErrno_InvalidArg;
  size_t overhead = xRtcDtlsBackendOverhead(d->backend);
  if (overhead >= d->backend->mtu) return xErrno_NotSupported;
  *out = d->backend->mtu - overhead;
  return xErrno_Ok;
}

void xRtcDtlsDestroy(xRtcDtls dtls) {
  Dtls *d = dtls;
  if (!d) return;
  xRtcDtlsBackendDestroy(d->backend);
  dtlsClear(d);
  free(d);
}
