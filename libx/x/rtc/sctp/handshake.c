/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>
#include <string.h>

#include <x/crypto/hmac_sha256.h>

static void sctpControl(Sctp *a, int type) {
  if (a->out.size && a->out.type == a->control) sctpInvalidate(a);
  a->control     = type;
  a->control_due = XRTC_SCTP_NEVER;
  a->attempts    = 0;
}

xErrno xRtcSctpStart(xRtcSctp handle, uint64_t now, const uint8_t nonce[XRTC_SCTP_SEED_SIZE]) {
  Sctp *a = handle;
  if (!nonce || sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state != xRtcSctpState_New) return xErrno_InvalidState;
  memcpy(a->seed, nonce, sizeof(a->seed));
  a->local.initiate_tag = xRtcSctpGet32(nonce);
  if (!a->local.initiate_tag) a->local.initiate_tag = 1;
  a->local.initial_tsn      = xRtcSctpGet32(nonce + 4);
  a->local.outbound_streams = a->config.outbound_streams;
  a->local.inbound_streams  = a->config.inbound_streams;
  a->local.rwnd             = sctpWindow(a);
  if (a->local.rwnd < 1500) a->local.rwnd = 1500;
  a->advertised_window = a->local.rwnd;
  a->next_tsn = a->next_request = a->local.initial_tsn;
  a->cumulative_ack             = a->next_tsn - 1;
  a->stats.state                = xRtcSctpState_Connecting;
  sctpControl(a, XRTC_SCTP_CHUNK_INIT);
  return xErrno_Ok;
}

static void sctpEstablish(Sctp *a, const XRtcSctpInit *peer) {
  if (a->stats.state != xRtcSctpState_Connecting) return;
  a->peer                   = *peer;
  a->peer_window            = peer->rwnd;
  a->received               = peer->initial_tsn - 1;
  a->expected_request       = peer->initial_tsn;
  a->stats.inbound_streams  = a->local.inbound_streams < peer->outbound_streams
                                ? a->local.inbound_streams
                                : peer->outbound_streams;
  a->stats.outbound_streams = a->local.outbound_streams < peer->inbound_streams
                                ? a->local.outbound_streams
                                : peer->inbound_streams;
  a->stats.state            = xRtcSctpState_Established;
  sctpControl(a, -1);
  free(a->echo);
  a->echo      = NULL;
  a->echo_size = 0;
  sctpPathReset(a);
  sctpEvent(a, (xRtcSctpEvent){.kind = xRtcSctpEventKind_Connected});
}

static void sctpInit(Sctp *a, const XRtcSctpChunk *chunk) {
  XRtcSctpInit init;
  if (xRtcSctpInitParse(&init, chunk)) {
    ++a->stats.packets_dropped;
    return;
  }
  if (chunk->type == XRTC_SCTP_CHUNK_INIT) {
    /* A crossed INIT is a separate offer. It must not replace the peer
     * chosen by our COOKIE-ECHO until its own cookie has been returned. */
    if (sctpLive(a) &&
        (a->peer.initiate_tag != init.initiate_tag || a->peer.initial_tsn != init.initial_tsn))
      return;
    xErrno err = xHmacSha256(a->seed, sizeof(a->seed), chunk->value, chunk->value_size, a->cookie);
    if (err) {
      sctpFinish(a, err, chunk->type);
      return;
    }
    a->offer = init;
    if (a->out.size && a->out.type == XRTC_SCTP_CHUNK_INIT_ACK) sctpInvalidate(a);
    a->init_ack = true;
    return;
  }
  if (a->control != XRTC_SCTP_CHUNK_INIT || !a->attempts) return;
  if (16 + xRtcSctpPad4(init.cookie_size) > a->stats.mtu) {
    ++a->stats.packets_dropped;
    return;
  }
  a->echo = malloc(init.cookie_size);
  if (!a->echo) {
    sctpFinish(a, xErrno_NoMemory, chunk->type);
    return;
  }
  memcpy(a->echo, init.cookie, init.cookie_size);
  a->echo_size = init.cookie_size;
  init.cookie  = NULL;
  a->peer      = init;
  sctpControl(a, XRTC_SCTP_CHUNK_COOKIE_ECHO);
}

void sctpHandshake(Sctp *a, const XRtcSctpChunk *chunk) {
  if (chunk->type == XRTC_SCTP_CHUNK_INIT || chunk->type == XRTC_SCTP_CHUNK_INIT_ACK) {
    sctpInit(a, chunk);
  } else if (chunk->type == XRTC_SCTP_CHUNK_COOKIE_ECHO) {
    if (!a->offer.initiate_tag || chunk->value_size != sizeof(a->cookie)) {
      ++a->stats.packets_dropped;
      return;
    }
    uint8_t different = 0;
    for (size_t i = 0; i < sizeof(a->cookie); ++i)
      different |= a->cookie[i] ^ chunk->value[i];
    if (different || (sctpLive(a) && a->offer.initiate_tag != a->peer.initiate_tag)) {
      ++a->stats.packets_dropped;
      return;
    }
    sctpEstablish(a, &a->offer);
    a->cookie_ack = true;
  } else if (a->control == XRTC_SCTP_CHUNK_COOKIE_ECHO && a->attempts && !chunk->value_size) {
    sctpEstablish(a, &a->peer);
  }
}

xErrno sctpControlBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  uint8_t type = (uint8_t)a->out.type;
  switch (type) {
  case XRTC_SCTP_CHUNK_INIT:
    xRtcSctpPut32(w->data + 4, 0);
    return xRtcSctpInitWrite(w, &a->local, false, NULL, 0);
  case XRTC_SCTP_CHUNK_INIT_ACK: {
    XRtcSctpInit reply = a->local;
    if (a->offer.inbound_streams < reply.outbound_streams)
      reply.outbound_streams = a->offer.inbound_streams;
    xRtcSctpPut32(w->data + 4, a->offer.initiate_tag);
    return xRtcSctpInitWrite(w, &reply, true, a->cookie, sizeof(a->cookie));
  }
  case XRTC_SCTP_CHUNK_COOKIE_ECHO:
    return xRtcSctpPacketChunk(w, type, 0, a->echo, a->echo_size);
  case XRTC_SCTP_CHUNK_SHUTDOWN: {
    uint8_t body[4];
    xRtcSctpPut32(body, a->received);
    return xRtcSctpPacketChunk(w, type, 0, body, sizeof(body));
  }
  default:
    return xRtcSctpPacketChunk(w, type, 0, NULL, 0);
  }
}

void sctpControlSent(Sctp *a) {
  switch (a->out.type) {
  case XRTC_SCTP_CHUNK_INIT_ACK:
    a->init_ack = false;
    return;
  case XRTC_SCTP_CHUNK_COOKIE_ACK:
    a->cookie_ack = false;
    return;
  case XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE:
    a->control = -1;
    sctpFinish(a, xErrno_Ok, 0);
    return;
  case XRTC_SCTP_CHUNK_SHUTDOWN:
    a->sent_shutdown = true;
    break;
  case XRTC_SCTP_CHUNK_SHUTDOWN_ACK:
    a->sent_shutdown_ack = true;
    break;
  default:
    break;
  }
  a->control_due = sctpDue(a, sctpBackoff(a, a->attempts++));
}

void sctpControlTimeout(Sctp *a) {
  ++a->stats.timeouts;
  if (a->attempts > XRTC_SCTP_MAX_RETRIES) sctpFinish(a, xErrno_Timeout, (uint32_t)a->control);
  a->control_due = XRTC_SCTP_NEVER;
}

void sctpDrain(Sctp *a) {
  if (a->stats.state != xRtcSctpState_Closing || a->control >= 0 || a->messages || a->tx) return;
  sctpControl(a, a->peer_shutdown ? XRTC_SCTP_CHUNK_SHUTDOWN_ACK : XRTC_SCTP_CHUNK_SHUTDOWN);
}

void sctpShutdown(Sctp *a, const XRtcSctpChunk *chunk) {
  if (!sctpLive(a)) return;
  if (chunk->type == XRTC_SCTP_CHUNK_SHUTDOWN) {
    if (chunk->value_size != 4) return;
    uint32_t ack = xRtcSctpGet32(chunk->value);
    if (sctpAfter(ack, a->next_tsn - 1)) return;
    XRtcSctpSack sack = {.cumulative_tsn = ack, .rwnd = a->peer_window};
    sctpAck(a, &sack);
    a->stats.state   = xRtcSctpState_Closing;
    a->peer_shutdown = true;
    if (a->control == XRTC_SCTP_CHUNK_SHUTDOWN) sctpControl(a, -1);
    if (a->control == XRTC_SCTP_CHUNK_SHUTDOWN_ACK) a->control_due = XRTC_SCTP_NEVER;
    sctpDrain(a);
  } else if (!chunk->value_size) {
    if (chunk->type == XRTC_SCTP_CHUNK_SHUTDOWN_ACK && a->sent_shutdown)
      sctpControl(a, XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE);
    if (chunk->type == XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE && a->sent_shutdown_ack)
      sctpFinish(a, xErrno_Ok, 0);
  }
}

xErrno xRtcSctpClose(xRtcSctp handle, uint64_t now) {
  Sctp *a = handle;
  if (sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state == xRtcSctpState_New || a->stats.state == xRtcSctpState_Connecting) {
    sctpFinish(a, xErrno_Ok, 0);
  } else if (a->stats.state == xRtcSctpState_Established) {
    a->stats.state = xRtcSctpState_Closing;
    sctpDrain(a);
  }
  return xErrno_Ok;
}
