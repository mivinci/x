/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

xErrno xBtHandleEvent(xBtSession handle, uint64_t now, const xBtInput *input) {
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err) return err;
  if (!input || input->endpoint < xBtEndpoint_Stream || input->endpoint > xBtEndpoint_Dht)
    return xErrno_InvalidArg;
  if (input->kind == xBtInputKind_Listening) {
    if (input->endpoint == xBtEndpoint_Stream)
      s->config.listen_port = input->address.port;
    else if (input->endpoint == xBtEndpoint_Dht)
      s->config.dht_port = input->address.port;
    return xErrno_Ok;
  }
  if (input->endpoint != xBtEndpoint_Stream) {
    if (input->kind != xBtInputKind_Writable) return xErrno_InvalidArg;
    s->blocked[input->endpoint] = false;
    return xErrno_Ok;
  }
  BtLink *peer = btLink(s, input->conn);
  if (!peer || peer->closing) return xErrno_NotFound;
  if (input->kind == xBtInputKind_Disconnected)
    btDisconnect(peer);
  else if (input->kind == xBtInputKind_Writable)
    peer->blocked = false;
  else
    return xErrno_InvalidArg;
  return xErrno_Ok;
}

xErrno btDatagram(BtSession *s, xBtEndpoint endpoint, const xBtAddress *to, xBtTorrentId id,
                  BtSpan data) {
  if (!btAddressValid(to) || !data.len || data.len > 65507) return xErrno_InvalidArg;
  if (s->packet_count >= 128) return xErrno_Busy;
  BtPacket *packet = malloc(sizeof(*packet) + data.len);
  if (!packet) return xErrno_NoMemory;
  packet->endpoint = endpoint;
  packet->address  = *to;
  packet->torrent  = id;
  packet->size     = data.len;
  memcpy(packet->data, data.data, data.len);
  xListAddTail(&s->datagrams, &packet->link);
  ++s->packet_count;
  return xErrno_Ok;
}

xErrno xBtHandleDatagram(xBtSession handle, uint64_t now, xBtEndpoint endpoint,
                         const xBtAddress *source, const uint8_t *data, size_t len) {
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err) return err;
  if (!btAddressValid(source) || !data || !len || len > 65507) return xErrno_InvalidArg;
  if (endpoint == xBtEndpoint_Tracker) return btTrackerInput(s, source, (BtSpan){data, len});
  if (endpoint == xBtEndpoint_Dht && s->config.enable_dht && !s->closing)
    return btDhtInput(s, source, (BtSpan){data, len});
  return xErrno_NotSupported;
}

static bool pollPacket(BtSession *s) {
  BtPacket *packet;
  xListForEachEntry(packet, &s->datagrams, link) {
    if (s->blocked[packet->endpoint]) continue;
    s->write = (xBtWrite){.id       = btId(s),
                          .endpoint = packet->endpoint,
                          .address  = packet->address,
                          .data     = packet->data,
                          .len      = packet->size};
    return true;
  }
  return false;
}

static bool pollStream(BtSession *s) {
  BtLink *peer;
  xListForEachEntry(peer, &s->links, link) {
    if (peer->closing || !peer->connected) continue;
    btDriveLink(peer);
    if (peer->closing || peer->blocked || xListEmpty(&peer->frames)) continue;
    BtFrame *frame = xContainerOf(peer->frames.next, BtFrame, link);
    s->write       = (xBtWrite){.id   = btId(s),
                                .conn = peer->id,
                                .data = frame->data + frame->pos,
                                .len  = frame->size - frame->pos};
    xListDel(&peer->link);
    xListAddTail(&s->links, &peer->link);
    return true;
  }
  return false;
}

xErrno xBtPollWrite(xBtSession handle, uint64_t now, xBtWrite *out) {
  BtSession *s = handle;
  if (!out) return xErrno_InvalidArg;
  xErrno err = btTime(s, now);
  if (err) return err;
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    btPlanHashes(t);
    btDiscoveryWrite(t);
  }
  if ((s->prefer_datagram && pollPacket(s)) || pollStream(s) || pollPacket(s)) {
    s->prefer_datagram = s->write.endpoint == xBtEndpoint_Stream;
    *out               = s->write;
    return xErrno_Ok;
  }
  return s->error ? s->error : xErrno_Again;
}

static void streamResult(BtSession *s, xBtConnId conn, xErrno status, size_t accepted) {
  BtLink *peer = btLink(s, conn);
  if (status == xErrno_Again) {
    peer->blocked = true;
    return;
  }
  if (status) {
    btDisconnect(peer);
    return;
  }
  BtFrame *frame     = xContainerOf(peer->frames.next, BtFrame, link);
  peer->write_expiry = btAfter(s->now, s->config.request_timeout_ns);
  peer->keepalive    = btAfter(s->now, BT_KEEP_ALIVE);
  frame->pos += accepted;
  if (frame->pos < frame->size) return;
  if (frame->request) {
    frame->request->sent    = true;
    frame->request->expires = peer->write_expiry;
  }
  if (frame->payload) {
    peer->torrent->stats.wire_uploaded += frame->size - 13;
    peer->torrent->dirty = true;
  }
  peer->queued -= frame->size;
  xListDel(&frame->link);
  free(frame);
}

xErrno xBtHandleWriteResult(xBtSession handle, uint64_t now, xBtWriteId id, xErrno status,
                            size_t accepted) {
  BtSession *s = handle;
  if (!s || !id || id != s->write.id || now < s->now || now == UINT64_MAX ||
      (status ? accepted != 0 : !accepted || accepted > s->write.len) ||
      (s->write.endpoint != xBtEndpoint_Stream && accepted && accepted != s->write.len))
    return xErrno_InvalidArg;
  s->now         = now;
  xBtWrite write = s->write;
  s->write.id    = 0;
  if (write.endpoint == xBtEndpoint_Stream) {
    streamResult(s, write.conn, status, accepted);
  } else if (status == xErrno_Again) {
    s->blocked[write.endpoint] = true;
  } else {
    BtPacket *packet = xContainerOf(write.data, BtPacket, data);
    xListDel(&packet->link);
    --s->packet_count;
    if (write.endpoint == xBtEndpoint_Tracker) btTrackerSent(btFind(s, packet->torrent), status);
    free(packet);
  }
  return xErrno_Ok;
}

static void timers(BtSession *s, uint64_t *deadline, bool expire) {
  BtLink *peer;
  xListForEachEntry(peer, &s->links, link) btLinkTimer(peer, deadline, expire);
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    btDiscoveryTimer(t, deadline, expire);
    // Checkpoint, stopped announces and CloseStore may still be deferred
    // while the torrent is draining and no longer online.
    if (t->deferred_jobs) {
      for (unsigned i = 0; i <= xBtJobKind_CloseStore; ++i) {
        if (!(t->deferred_jobs & XBT_JOB(i))) continue;
        if (expire && t->retry_at[i] <= s->now)
          t->deferred_jobs &= ~XBT_JOB(i);
        else
          btDeadline(deadline, t->retry_at[i]);
      }
    }
    if (!btOnline(t)) continue;
    if (t->checkpoint_needed && !t->control_pending && t->stats.state == xBtState_Active &&
        t->checkpoint_at > s->now)
      btDeadline(deadline, t->checkpoint_at);
    if (t->proof_deadline) {
      if (expire && s->now >= t->proof_deadline) {
        btExpireHashes(t);
        continue;
      }
      btDeadline(deadline, t->proof_deadline);
    }
    BtPiece *piece, *next;
    xListForEachEntrySafe(piece, next, &t->pieces, link) {
      if (piece->stage != BT_RECEIVING) continue;
      uint64_t limit   = btAfter(piece->last_progress, s->config.request_timeout_ns);
      uint64_t endgame = btAfter(piece->last_progress, s->config.request_timeout_ns / 2);
      if (t->stats.connections > 1 && endgame > s->now) btDeadline(deadline, endgame);
      if (expire && s->now >= limit)
        btDropPiece(t, piece);
      else
        btDeadline(deadline, limit);
    }
  }
  if (s->config.enable_dht && !s->closing) btDhtTimer(s, deadline, expire);
}

xErrno xBtPollTimeout(xBtSession handle, uint64_t *deadline) {
  BtSession *s = handle;
  if (!s || !deadline) return xErrno_InvalidArg;
  *deadline = UINT64_MAX;
  timers(s, deadline, false);
  return *deadline == UINT64_MAX ? xErrno_Again : xErrno_Ok;
}

xErrno xBtHandleTimeout(xBtSession handle, uint64_t now) {
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err) return err;
  uint64_t deadline = UINT64_MAX;
  timers(s, &deadline, true);
  return s->error;
}
