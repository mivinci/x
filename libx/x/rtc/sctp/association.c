/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sctp_internal.h"

#include <stdlib.h>
#include <string.h>

static void sctpDefaults(xRtcSctpConfig *c) {
  if (!c->local_port) c->local_port = 5000;
  if (!c->remote_port) c->remote_port = 5000;
  if (!c->outbound_streams) c->outbound_streams = XRTC_SCTP_MAX_STREAMS;
  if (!c->inbound_streams) c->inbound_streams = XRTC_SCTP_MAX_STREAMS;
  if (!c->max_message_size) c->max_message_size = 262144;
  if (!c->receive_buffer_size) c->receive_buffer_size = 1048576;
  if (!c->send_buffer_size) c->send_buffer_size = 1048576;
  if (!c->path_mtu) c->path_mtu = XRTC_SCTP_MTU_DEFAULT;
  if (!c->max_retransmit_rto_ms || c->max_retransmit_rto_ms > XRTC_SCTP_RTO_MAX_MS)
    c->max_retransmit_rto_ms = XRTC_SCTP_RTO_MAX_MS;
  if (!c->ack_delay_ms) c->ack_delay_ms = XRTC_SCTP_ACK_DELAY_MS;
  if (c->ack_delay_ms > 500) c->ack_delay_ms = 500;
  if (!c->max_fragments) c->max_fragments = 256;
  if (!c->queue_capacity) c->queue_capacity = 256;
}

xErrno xRtcSctpCreate(const xRtcSctpConfig *config, xRtcSctp *out) {
  if (!out) return xErrno_InvalidArg;
  *out             = NULL;
  xRtcSctpConfig c = {0};
  if (config) c = *config;
  sctpDefaults(&c);
  if (c.path_mtu < XRTC_SCTP_MIN_MTU || c.path_mtu > UINT16_MAX) return xErrno_InvalidArg;
  Sctp *a = calloc(1, sizeof(*a));
  if (!a) return xErrno_NoMemory;
  a->config         = c;
  a->stats.mtu      = c.path_mtu;
  a->out.data       = malloc(c.path_mtu);
  a->event_capacity = 4U * c.queue_capacity + 8U;
  a->events         = calloc(a->event_capacity, sizeof(*a->events));
  if (!a->out.data || !a->events) {
    xRtcSctpDestroy(a);
    return xErrno_NoMemory;
  }
  a->control     = -1;
  a->control_due = a->probe_due = a->t3 = a->ack_due = a->forward_due = XRTC_SCTP_NEVER;
  a->first_data                                                       = true;
  a->last_stream                                                      = UINT16_MAX;
  sctpPathReset(a);
  *out = a;
  return xErrno_Ok;
}

xErrno sctpTime(Sctp *a, uint64_t now) {
  if (!a || now < a->now) return xErrno_InvalidArg;
  a->now = now;
  return xErrno_Ok;
}

bool sctpRoom(const Sctp *a) {
  /* Every accepted message and reset owns a future event slot. */
  return a->event_count + a->send_count + a->reset_count + 3 < a->event_capacity;
}

void sctpEvent(Sctp *a, xRtcSctpEvent event) {
  event.state   = a->stats.state;
  size_t at     = (a->event_head + a->event_count) % a->event_capacity;
  a->events[at] = event;
  ++a->event_count;
}

xErrno xRtcSctpPollEvent(xRtcSctp handle, xRtcSctpEvent *out) {
  Sctp *a = handle;
  if (!a || !out) return xErrno_InvalidArg;
  if (!a->event_count) return xErrno_Again;
  *out          = a->events[a->event_head];
  a->event_head = (a->event_head + 1) % a->event_capacity;
  --a->event_count;
  if (sctpLive(a) && sctpRoom(a)) {
    if (a->fragments) sctpDeliver(a);
    sctpResetProgress(a);
  }
  return xErrno_Ok;
}

void sctpReply(Sctp *a, uint8_t type, const uint8_t *data, size_t size) {
  if (a->reply_count >= a->config.queue_capacity || xRtcSctpPad4(size) + 16 > a->stats.mtu) return;
  SctpReply *reply = malloc(sizeof(*reply) + size);
  if (!reply) return;
  reply->next = NULL;
  reply->type = type;
  reply->size = size;
  memcpy(reply->data, data, size);
  if (a->reply_tail)
    a->reply_tail->next = reply;
  else
    a->replies = reply;
  a->reply_tail = reply;
  ++a->reply_count;
}

static void sctpPopReply(Sctp *a) {
  SctpReply *reply = a->replies;
  a->replies       = reply->next;
  if (!a->replies) a->reply_tail = NULL;
  --a->reply_count;
  free(reply);
}

void sctpInvalidate(Sctp *a) {
  if (a->out.fresh) free(a->out.tx);
  a->out.fresh = false;
  a->out.tx    = NULL;
  a->out.reset = NULL;
  a->out.size  = 0;
}

void sctpFinish(Sctp *a, xErrno error, uint32_t reason) {
  if (a->stats.state == xRtcSctpState_Failed || a->stats.state == xRtcSctpState_Closed) return;
  a->stats.state = error ? xRtcSctpState_Failed : xRtcSctpState_Closed;
  sctpInvalidate(a);
  a->out.blocked = false;
  a->control     = -1;
  sctpDropSend(a);
  while (a->replies)
    sctpPopReply(a);
  sctpEvent(a, (xRtcSctpEvent){.kind  = error ? xRtcSctpEventKind_Failed : xRtcSctpEventKind_Closed,
                               .error = error,
                               .reason = reason});
}

static bool sctpDispatch(Sctp *a, const XRtcSctpChunk *chunk) {
  switch (chunk->type) {
  case XRTC_SCTP_CHUNK_INIT:
  case XRTC_SCTP_CHUNK_INIT_ACK:
  case XRTC_SCTP_CHUNK_COOKIE_ECHO:
  case XRTC_SCTP_CHUNK_COOKIE_ACK:
    sctpHandshake(a, chunk);
    return sctpLive(a);
  case XRTC_SCTP_CHUNK_ABORT:
    sctpFinish(a, xErrno_Cancelled, chunk->value_size >= 4 ? xRtcSctpGet16(chunk->value) : 0);
    return false;
  case XRTC_SCTP_CHUNK_SHUTDOWN:
  case XRTC_SCTP_CHUNK_SHUTDOWN_ACK:
  case XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE:
    sctpShutdown(a, chunk);
    return false;
  default:
    break;
  }
  if (!sctpLive(a)) return false;
  switch (chunk->type) {
  case XRTC_SCTP_CHUNK_DATA:
    sctpReceive(a, chunk);
    break;
  case XRTC_SCTP_CHUNK_SACK: {
    XRtcSctpSack sack;
    if (!xRtcSctpSackParse(&sack, chunk))
      sctpAck(a, &sack);
    else
      ++a->stats.packets_dropped;
    break;
  }
  case XRTC_SCTP_CHUNK_HEARTBEAT:
  case XRTC_SCTP_CHUNK_HEARTBEAT_ACK:
    sctpHeartbeat(a, chunk);
    break;
  case XRTC_SCTP_CHUNK_FORWARD_TSN:
    if (a->peer.forward_tsn) sctpForwardReceive(a, chunk);
    break;
  case XRTC_SCTP_CHUNK_RECONFIG:
    if (a->peer.reconfig) sctpReconfig(a, chunk);
    break;
  case XRTC_SCTP_CHUNK_PAD:
  case XRTC_SCTP_CHUNK_ERROR:
    break;
  default:
    if ((chunk->type & 0x40U) && chunk->length <= a->stats.mtu - 20) {
      size_t   size  = chunk->length + 4U;
      uint8_t *cause = malloc(size);
      if (cause) {
        xRtcSctpPut16(cause, 6); /* Unrecognized Chunk Type */
        xRtcSctpPut16(cause + 2, (uint16_t)size);
        memcpy(cause + 4, chunk->value - 4, chunk->length);
        sctpReply(a, XRTC_SCTP_CHUNK_ERROR, cause, size);
        free(cause);
      }
    }
    return (chunk->type & 0x80U) != 0;
  }
  return sctpLive(a);
}

xErrno xRtcSctpHandleRead(xRtcSctp handle, uint64_t now, const uint8_t *data, size_t size) {
  Sctp *a = handle;
  if (!data || sctpTime(a, now)) return xErrno_InvalidArg;
  if (a->stats.state == xRtcSctpState_New) return xErrno_InvalidState;
  XRtcSctpPacket packet;
  if (xRtcSctpPacketParse(&packet, data, size) || packet.source_port != a->config.remote_port ||
      packet.destination_port != a->config.local_port) {
    ++a->stats.packets_dropped;
    return xErrno_Ok;
  }
  uint8_t  type = data[12];
  uint32_t tag  = type == XRTC_SCTP_CHUNK_INIT ? 0 : a->local.initiate_tag;
  if ((type == XRTC_SCTP_CHUNK_ABORT || type == XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE) &&
      (data[13] & 1U) && a->peer.initiate_tag)
    tag = a->peer.initiate_tag;
  if (packet.verification_tag != tag) {
    ++a->stats.packets_dropped;
    return xErrno_Ok;
  }
  if (a->stats.state == xRtcSctpState_Failed) return xErrno_Ok;
  if (a->stats.state == xRtcSctpState_Closed) {
    if (type == XRTC_SCTP_CHUNK_SHUTDOWN_ACK && a->sent_shutdown)
      a->control = XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE;
    return xErrno_Ok;
  }
  if (sctpLive(a)) {
    sctpExpire(a);
    if (!sctpLive(a)) return xErrno_Ok;
  }
  XRtcSctpChunkIter iter;
  XRtcSctpChunk     chunk;
  xRtcSctpChunkIterInit(&iter, &packet);
  while (!xRtcSctpChunkIterNext(&iter, &chunk)) {
    if (!sctpDispatch(a, &chunk)) break;
  }
  if (sctpLive(a)) {
    sctpResetProgress(a);
    sctpDrain(a);
  }
  return xErrno_Ok;
}

static xErrno sctpBuild(Sctp *a, XRtcSctpPacketWriter *w) {
  SctpOutput *out = &a->out;
  if (a->stats.state == xRtcSctpState_Closed) {
    if (a->control != XRTC_SCTP_CHUNK_SHUTDOWN_COMPLETE) return xErrno_Again;
    out->type = a->control;
    return sctpControlBuild(a, w);
  }
  if (a->control == XRTC_SCTP_CHUNK_INIT && !a->attempts) {
    out->type = a->control;
    return sctpControlBuild(a, w);
  }
  if (a->cookie_ack || a->init_ack || (a->control >= 0 && a->control_due == XRTC_SCTP_NEVER)) {
    out->type = a->cookie_ack ? XRTC_SCTP_CHUNK_COOKIE_ACK
                : a->init_ack ? XRTC_SCTP_CHUNK_INIT_ACK
                              : a->control;
    return sctpControlBuild(a, w);
  }
  if (!sctpLive(a)) return xErrno_Again;
  if (a->replies) {
    out->type        = XRTC_SCTP_REPLY;
    SctpReply *reply = a->replies;
    return xRtcSctpPacketChunk(w, reply->type, 0, reply->data, reply->size);
  }
  if (a->sack) {
    out->type = XRTC_SCTP_CHUNK_SACK;
    return sctpSackBuild(a, w);
  }
  if (a->tx && !a->tx->message && a->forward_due == XRTC_SCTP_NEVER) {
    out->type = XRTC_SCTP_CHUNK_FORWARD_TSN;
    return sctpForwardBuild(a, w);
  }
  SctpStream *reset = sctpNextReset(a);
  if (reset && !reset->queued && reset->due == XRTC_SCTP_NEVER) {
    out->type  = XRTC_SCTP_CHUNK_RECONFIG;
    out->reset = reset;
    return sctpResetBuild(a, w);
  }
  if (a->probe && a->probe_due == XRTC_SCTP_NEVER) {
    out->type = XRTC_SCTP_CHUNK_HEARTBEAT;
    return sctpProbeBuild(a, w);
  }
  out->type = XRTC_SCTP_CHUNK_DATA;
  return sctpDataBuild(a, w);
}

xErrno xRtcSctpPollWrite(xRtcSctp handle, uint64_t now, xRtcSctpWrite *out) {
  Sctp *a = handle;
  if (!out || sctpTime(a, now)) return xErrno_InvalidArg;
  if (sctpLive(a)) {
    sctpExpire(a);
    sctpDrain(a);
  }
  if (a->out.blocked || a->stats.state == xRtcSctpState_Failed) return xErrno_Again;
  if (!a->out.size) {
    XRtcSctpPacketWriter writer;
    xRtcSctpPacketBegin(&writer, a->out.data, a->stats.mtu, a->config.local_port,
                        a->config.remote_port, a->peer.initiate_tag);
    xErrno err = sctpBuild(a, &writer);
    if (!err) err = xRtcSctpPacketFinish(&writer);
    if (err) {
      sctpInvalidate(a);
      return err;
    }
    a->out.size = writer.size;
    ++a->out.id;
  }
  *out = (xRtcSctpWrite){a->out.id, a->out.data, a->out.size};
  return xErrno_Ok;
}

xErrno xRtcSctpHandleWriteResult(xRtcSctp handle, uint64_t now, uint64_t id, xErrno result) {
  Sctp *a = handle;
  if (sctpTime(a, now)) return xErrno_InvalidArg;
  if (!a->out.size || a->out.id != id || a->out.blocked) return xErrno_InvalidState;
  if (result == xErrno_Again) {
    a->out.blocked = true;
    return xErrno_Ok;
  }
  if (result) {
    ++a->stats.packets_dropped;
    sctpInvalidate(a);
    sctpFinish(a, result, 0);
    return xErrno_Ok;
  }
  switch (a->out.type) {
  case XRTC_SCTP_REPLY:
    sctpPopReply(a);
    break;
  case XRTC_SCTP_CHUNK_DATA:
    sctpDataSent(a);
    break;
  case XRTC_SCTP_CHUNK_SACK:
    a->advertised_window = sctpWindow(a);
    a->sack              = false;
    a->duplicate_count   = 0;
    a->ack_due           = XRTC_SCTP_NEVER;
    break;
  case XRTC_SCTP_CHUNK_RECONFIG: {
    SctpStream *s = a->out.reset;
    s->due        = sctpDue(a, sctpBackoff(a, s->attempts++));
    break;
  }
  case XRTC_SCTP_CHUNK_FORWARD_TSN:
    a->forward_due = sctpDue(a, sctpBackoff(a, a->forward_attempts++));
    break;
  case XRTC_SCTP_CHUNK_HEARTBEAT:
    a->probe_due = sctpDue(a, sctpBackoff(a, a->probe_attempts++));
    break;
  default:
    sctpControlSent(a);
    break;
  }
  sctpInvalidate(a);
  return xErrno_Ok;
}

xErrno xRtcSctpHandleWritable(xRtcSctp handle, uint64_t now) {
  Sctp *a = handle;
  if (sctpTime(a, now)) return xErrno_InvalidArg;
  if (!a->out.blocked) return xErrno_InvalidState;
  a->out.blocked = false;
  return xErrno_Ok;
}

xErrno xRtcSctpPollTimeout(xRtcSctp handle, uint64_t *out) {
  Sctp *a = handle;
  if (!a || !out) return xErrno_InvalidArg;
  if (!sctpLive(a) && a->stats.state != xRtcSctpState_Connecting) return xErrno_Again;
  uint64_t due = a->control_due;
  sctpEarlier(&due, a->ack_due);
  sctpEarlier(&due, a->t3);
  if (a->send_count && a->window_probe_at > a->now) sctpEarlier(&due, a->window_probe_at);
  sctpEarlier(&due, a->forward_due);
  sctpEarlier(&due, a->probe_due);
  for (SctpStream *s = a->resets; s; s = s->reset_next)
    sctpEarlier(&due, s->due);
  for (SctpMessage *m = a->messages; m; m = m->next)
    sctpEarlier(&due, m->deadline);
  if (due == XRTC_SCTP_NEVER) return xErrno_Again;
  *out = due;
  return xErrno_Ok;
}

xErrno xRtcSctpHandleTimeout(xRtcSctp handle, uint64_t now) {
  Sctp *a = handle;
  if (sctpTime(a, now)) return xErrno_InvalidArg;
  if (!sctpLive(a) && a->stats.state != xRtcSctpState_Connecting) return xErrno_Ok;
  if (a->control_due != XRTC_SCTP_NEVER && now >= a->control_due) sctpControlTimeout(a);
  if (!sctpLive(a)) return xErrno_Ok;
  sctpExpire(a);
  if (a->ack_due != XRTC_SCTP_NEVER && now >= a->ack_due) sctpSackNow(a);
  if (a->t3 != XRTC_SCTP_NEVER && now >= a->t3) sctpT3(a);
  if (a->forward_due != XRTC_SCTP_NEVER && now >= a->forward_due) {
    a->forward_due = XRTC_SCTP_NEVER;
    ++a->stats.timeouts;
    if (a->forward_attempts > XRTC_SCTP_MAX_RETRIES)
      sctpFinish(a, xErrno_Timeout, XRTC_SCTP_CHUNK_FORWARD_TSN);
  }
  if (a->probe_due != XRTC_SCTP_NEVER && now >= a->probe_due) {
    a->probe_due = XRTC_SCTP_NEVER;
    if (a->probe_attempts >= 3) a->probe = false;
  }
  if (sctpLive(a)) sctpResetTimeout(a);
  sctpDrain(a);
  return xErrno_Ok;
}

xErrno xRtcSctpStatus(xRtcSctp handle, xRtcSctpState *out) {
  Sctp *a = handle;
  if (!a || !out) return xErrno_InvalidArg;
  *out = a->stats.state;
  return xErrno_Ok;
}

xErrno xRtcSctpGetStats(xRtcSctp handle, xRtcSctpStats *out) {
  Sctp *a = handle;
  if (!a || !out) return xErrno_InvalidArg;
  *out      = a->stats;
  out->rwnd = sctpWindow(a);
  return xErrno_Ok;
}

void xRtcSctpDestroy(xRtcSctp handle) {
  Sctp *a = handle;
  if (!a) return;
  sctpInvalidate(a);
  sctpDropSend(a);
  sctpDropReceive(a);
  while (a->replies)
    sctpPopReply(a);
  for (size_t i = 0; i < 256; ++i) {
    SctpStream *s = a->streams[i];
    while (s) {
      SctpStream *next = s->next;
      free(s);
      s = next;
    }
  }
  free(a->peer_streams);
  free(a->events);
  free(a->echo);
  free(a->out.data);
  free(a);
}
