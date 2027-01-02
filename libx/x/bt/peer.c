/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

static const uint8_t protocol[] = "\023BitTorrent protocol";

BtLink *btLink(BtSession *s, xBtConnId id) {
  BtLink *peer;
  xListForEachEntry(peer, &s->links, link) if (peer->id == id) return peer;
  return NULL;
}

BtLink *btNewLink(BtSession *s, BtTorrent *t, const xBtPeer *source) {
  if (s->link_count >= s->config.max_connections) return NULL;
  BtLink *peer = calloc(1, sizeof(*peer));
  if (!peer) return NULL;
  peer->window        = s->config.request_window;
  peer->request_limit = peer->window;
  peer->requests      = calloc(2 * peer->window, sizeof(*peer->requests));
  peer->input         = malloc(BT_HANDSHAKE);
  if (!peer->requests || !peer->input) {
    free(peer->input);
    free(peer->requests);
    free(peer);
    return NULL;
  }
  peer->input_need    = BT_HANDSHAKE;
  peer->session       = s;
  peer->torrent       = t;
  peer->id            = btId(s);
  peer->last_input    = s->now;
  peer->peer          = *source;
  peer->outgoing      = t != NULL;
  peer->remote_choked = true;
  peer->keepalive     = btAfter(s->now, BT_KEEP_ALIVE);
  if (t) {
    peer->v2      = source->identity == xBtHashKind_V2 || !t->v1.kind;
    peer->upgrade = !peer->v2 && t->v2.kind;
    memcpy(peer->identity, peer->v2 ? t->v2.bytes : t->v1.bytes, 20);
    ++t->stats.connections;
    t->dirty = true;
  }
  ++s->link_count;
  xListInit(&peer->frames);
  xListAddTail(&s->links, &peer->link);
  return peer;
}

void btFreeLink(BtLink *peer) {
  BtFrame *frame, *next;
  xListForEachEntrySafe(frame, next, &peer->frames, link) {
    xListDel(&frame->link);
    free(frame);
  }
  --peer->session->link_count;
  xListDel(&peer->link);
  free(peer->requests);
  free(peer->input);
  free(peer->available);
  free(peer->pex_sources);
  free(peer->advertised);
  free(peer->early_have);
  free(peer);
}

static void rarity(BtLink *peer, int delta) {
  BtTorrent *t = peer->torrent;
  if (!peer->available || !t->meta || !peer->counted) return;
  for (uint32_t i = 0; i < t->meta->info.piece_count; ++i)
    if (btTest(peer->available, i)) t->rarity[i] = (uint16_t)(t->rarity[i] + delta);
}

void btDisconnect(BtLink *peer) {
  if (peer->closing) return;
  peer->closing = true;
  BtTorrent *t  = peer->torrent;
  if (!t) return;
  for (unsigned i = 0; i < peer->window * 2; ++i)
    btWithdraw(peer, &peer->requests[i], false);
  btCancelUpload(peer, NULL);
  btProofPeerLost(peer);
  if (peer->id == t->metadata_peer && !t->verifying) btResetMetadata(t);
  btCancelWork(peer->session, 0, peer->id, 0);
  rarity(peer, -1);
  if (peer->counted && t->active_bytes) t->lost_source = true;
  --t->stats.connections;
  t->dirty = true;
  btPeerLost(peer);
}

void btDisconnectAll(BtTorrent *t) {
  BtLink *peer;
  xListForEachEntry(peer, &t->session->links, link) if (peer->torrent == t) btDisconnect(peer);
}

static BtFrame *queue(BtLink *peer, size_t size) {
  BtSession *s = peer->session;
  if (peer->closing || size > s->config.send_bytes - peer->queued) return NULL;
  BtFrame *frame = calloc(1, sizeof(*frame) + size);
  if (!frame) {
    s->error = xErrno_NoMemory;
    return NULL;
  }
  if (xListEmpty(&peer->frames)) peer->write_expiry = btAfter(s->now, s->config.request_timeout_ns);
  frame->size = size;
  peer->queued += size;
  xListAddTail(&peer->frames, &frame->link);
  return frame;
}

BtFrame *btMessage(BtLink *peer, uint8_t type, size_t payload) {
  if (payload > BT_MAX_FRAME - 1) return NULL;
  BtFrame *frame = queue(peer, payload + 5);
  if (frame) {
    xWriteBe32(frame->data, (uint32_t)payload + 1);
    frame->data[4] = type;
  }
  return frame;
}

bool btSendRange(BtLink *peer, uint8_t type, xBtRange range, BtRequest *request) {
  BtFrame *frame = btMessage(peer, type, 12);
  if (!frame) return false;
  frame->request = request;
  xWriteBe32(frame->data + 5, range.piece);
  xWriteBe32(frame->data + 9, range.begin);
  xWriteBe32(frame->data + 13, range.length);
  return true;
}

bool btSendBlock(BtLink *peer, const BtRead *read) {
  BtFrame *frame = btMessage(peer, 7, read->range.length + 8);
  if (!frame) return false;
  frame->payload = true;
  xWriteBe32(frame->data + 5, read->range.piece);
  xWriteBe32(frame->data + 9, read->range.begin);
  memcpy(frame->data + 13, read->buffer->data, read->range.length);
  return true;
}

static void sendHandshake(BtLink *peer) {
  BtFrame *frame = queue(peer, BT_HANDSHAKE);
  if (!frame) {
    btDisconnect(peer);
    return;
  }
  memcpy(frame->data, protocol, 20);
  frame->data[25] = 0x10; // BEP 10
  if (peer->upgrade) frame->data[27] |= 0x10;
  if (btPublic(peer->torrent) && peer->session->config.enable_dht) frame->data[27] |= 1;
  memcpy(frame->data + 28, peer->identity, 20);
  memcpy(frame->data + 48, peer->session->peer_id, 20);
}

void btConnected(BtLink *peer) {
  peer->connected  = true;
  peer->last_input = peer->session->now;
  if (peer->outgoing) sendHandshake(peer);
}

xErrno xBtAccept(xBtSession handle, uint64_t now, const xBtPeer *source, xBtConnId *out) {
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err) return err;
  if (!source || !out || source->transport < xBtTransport_Tcp ||
      source->transport > xBtTransport_WebRtc)
    return xErrno_InvalidArg;
  if (s->closing) return xErrno_InvalidState;
  if ((source->transport == xBtTransport_Utp && !s->config.enable_utp) ||
      (source->transport == xBtTransport_WebRtc && !s->config.enable_webtorrent))
    return xErrno_NotSupported;
  if (s->link_count >= s->config.max_connections) return xErrno_Busy;
  BtLink *peer = btNewLink(s, NULL, source);
  if (!peer) return xErrno_NoMemory;
  btConnected(peer);
  *out = peer->id;
  return xErrno_Ok;
}

xErrno xBtAttach(xBtSession handle, uint64_t now, xBtTorrentId id, xBtHashKind hash,
                 xBtConnId *out) {
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err) return err;
  if (!out || !hash) return xErrno_InvalidArg;
  if (!s->config.enable_webtorrent) return xErrno_NotSupported;
  BtTorrent *t = btFind(s, id);
  if (!t || !btOnline(t) || (hash != t->v1.kind && hash != t->v2.kind)) return xErrno_NotFound;
  if (s->link_count >= s->config.max_connections) return xErrno_Busy;
  xBtPeer source = {.transport = xBtTransport_WebRtc, .identity = hash};
  BtLink *peer   = btNewLink(s, t, &source);
  if (!peer) return xErrno_NoMemory;
  peer->tracker_attached = true;
  btConnected(peer);
  *out = peer->id;
  return xErrno_Ok;
}

static bool validBits(const BtTorrent *t, BtSpan bits) {
  if (bits.len != t->bitfield_bytes) return false;
  unsigned tail = t->meta->info.piece_count % 8;
  return !tail || !(bits.data[bits.len - 1] & ((1u << (8 - tail)) - 1));
}

static void have(BtLink *peer, uint32_t index) {
  if (btTest(peer->available, index)) return;
  btSet(peer->available, index, true);
  if (index < peer->interest_cursor) peer->interest_cursor = index;
  ++peer->torrent->rarity[index];
}

void btLinkMetadata(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  if (!peer->handshake || peer->closing || !t->meta || peer->counted) return;
  if (peer->bitfield_seen && !validBits(t, (BtSpan){peer->available, peer->bitfield_bytes})) {
    btDisconnect(peer);
    return;
  }
  if (!peer->available) {
    peer->available = calloc(t->bitfield_bytes + 1, 1);
    if (!peer->available) {
      peer->session->error = xErrno_NoMemory;
      return;
    }
    peer->bitfield_bytes = t->bitfield_bytes;
  }
  peer->counted = true;
  rarity(peer, 1);
  for (uint32_t i = 0; i < peer->early_count; ++i) {
    if (peer->early_have[i] >= t->meta->info.piece_count) {
      btDisconnect(peer);
      return;
    }
    have(peer, peer->early_have[i]);
  }
  free(peer->early_have);
  peer->early_have  = NULL;
  peer->early_count = 0;
  if (t->stats.available_bytes && (t->options.upload || t->options.seed)) {
    BtFrame *bits = btMessage(peer, 5, t->bitfield_bytes);
    if (!bits) {
      btDisconnect(peer);
      return;
    }
    memcpy(bits->data + 5, t->available, t->bitfield_bytes);
  }
}

void btAnnouncePiece(BtTorrent *t, uint32_t index) {
  if (!t->options.upload && !t->options.seed) return;
  BtLink *peer;
  xListForEachEntry(peer, &t->session->links, link) {
    if (peer->torrent != t || !peer->handshake || peer->closing) continue;
    BtFrame *frame = btMessage(peer, 4, 4);
    if (frame)
      xWriteBe32(frame->data + 5, index);
    else
      btDisconnect(peer);
  }
}

static bool duplicate(BtLink *peer) {
  BtLink    *other;
  BtSession *s = peer->session;
  xListForEachEntry(other, &s->links, link) {
    if (other == peer || !other->handshake || other->closing || other->torrent != peer->torrent ||
        memcmp(other->peer_id, peer->peer_id, 20))
      continue;
    if (other->outgoing == peer->outgoing ||
        peer->outgoing != (memcmp(s->peer_id, peer->peer_id, 20) < 0))
      return true;
    btDisconnect(other);
  }
  return false;
}

static xErrno handshake(BtLink *peer, const uint8_t *data) {
  BtSession *s = peer->session;
  if (memcmp(data, protocol, 20) || !memcmp(data + 48, s->peer_id, 20)) return xErrno_InvalidArg;
  bool       v2 = false;
  BtTorrent *t  = btRoute(s, data + 28, &v2);
  if (!t || (peer->torrent && t != peer->torrent)) return xErrno_NotFound;
  if (peer->outgoing) {
    if (v2 != peer->v2 && !(v2 && peer->upgrade)) return xErrno_InvalidArg;
  } else {
    if (btPrivate(t) && !btTrackerAllows(t, peer)) return xErrno_NotFound;
    peer->torrent = t;
    ++t->stats.connections;
    t->dirty = true;
    if (!v2 && (data[27] & 0x10) && t->v2.kind) v2 = true;
  }
  peer->v2 = v2;
  memcpy(peer->identity, v2 ? t->v2.bytes : t->v1.bytes, 20);
  memcpy(peer->peer_id, data + 48, 20);
  if (duplicate(peer)) return xErrno_AlreadyExists;
  peer->handshake = true;
  peer->extension = (data[25] & 0x10) != 0;
  if (!peer->outgoing) sendHandshake(peer);
  btLinkMetadata(peer);
  if (peer->extension) btExtendedHandshake(peer);
  if ((data[27] & 1) && btPublic(t) && s->config.enable_dht && s->config.dht_port) {
    BtFrame *port = btMessage(peer, 9, 2);
    if (port) xWriteBe16(port->data + 5, s->config.dht_port);
  }
  return peer->closing ? xErrno_InvalidState : xErrno_Ok;
}

static xErrno receiveBitfield(BtLink *peer, BtSpan bits) {
  BtTorrent *t = peer->torrent;
  if (peer->bitfield_seen || peer->received_message || bits.len > XBT_MAX_PIECES / 8)
    return xErrno_InvalidArg;
  if (t->meta && !validBits(t, bits)) return xErrno_InvalidArg;
  if (!peer->available) {
    peer->available = malloc(bits.len + 1);
    if (!peer->available) return xErrno_NoMemory;
    peer->bitfield_bytes = bits.len;
  }
  memcpy(peer->available, bits.data, bits.len);
  peer->interest_cursor = 0;
  peer->bitfield_seen   = true;
  rarity(peer, 1);
  return xErrno_Ok;
}

static xErrno receiveHave(BtLink *peer, uint32_t index) {
  if (peer->torrent->meta) {
    if (index >= peer->torrent->meta->info.piece_count) return xErrno_InvalidArg;
    have(peer, index);
  } else {
    if (index >= XBT_MAX_PIECES || peer->early_count == 1024) return xErrno_InvalidArg;
    if (!peer->early_have) {
      peer->early_have = malloc(1024 * sizeof(*peer->early_have));
      if (!peer->early_have) return xErrno_NoMemory;
    }
    peer->early_have[peer->early_count++] = index;
  }
  return xErrno_Ok;
}

static xErrno receiveRange(BtLink *peer, uint8_t kind, const uint8_t *p) {
  xBtRange range = {xReadBe32(p), xReadBe32(p + 4), xReadBe32(p + 8)};
  if (kind == 16) return peer->v2 ? btReject(peer, range) : xErrno_InvalidArg;
  if (kind == 8) {
    btCancelUpload(peer, &range);
    return xErrno_Ok;
  }
  if (!peer->torrent->meta) return xErrno_InvalidArg;
  xErrno err = btUpload(peer, range);
  if (err != xErrno_Again) return err;
  if (peer->v2) return btSendRange(peer, 16, range, NULL) ? xErrno_Ok : xErrno_Busy;
  if (!peer->unchoked || !peer->remote_interested || !btTest(peer->torrent->available, range.piece))
    return xErrno_Ok;
  return xErrno_Again;
}

static xErrno message(BtLink *peer, const uint8_t *frame, size_t len) {
  if (!len) return xErrno_Ok;
  uint8_t type = frame[0];
  BtSpan  body = {frame + 1, len - 1};
  if (type == 5) return receiveBitfield(peer, body);
  if (type == 20) return peer->extension && body.len ? btExtension(peer, body) : xErrno_InvalidArg;
  peer->received_message = true;
  if (type <= 3) {
    if (body.len) return xErrno_InvalidArg;
    if (type <= 1) {
      peer->remote_choked = type == 0;
      if (!type && !peer->v2) {
        for (uint32_t i = 0; i < peer->window * 2; ++i)
          btWithdraw(peer, &peer->requests[i], false);
      }
    } else {
      peer->remote_interested = type == 2;
    }
    return xErrno_Ok;
  }
  if (type == 4 && body.len == 4) return receiveHave(peer, xReadBe32(body.data));
  if ((type == 6 || type == 8 || type == 16) && body.len == 12)
    return receiveRange(peer, type, body.data);
  if (type == 7 && body.len > 8 && body.len <= XBT_BLOCK_SIZE + 8)
    return btReceiveBlock(peer, xReadBe32(body.data), xReadBe32(body.data + 4),
                          (BtSpan){body.data + 8, body.len - 8});
  if (type == 9 && body.len == 2) {
    if (btPublic(peer->torrent) && peer->session->config.enable_dht) {
      xBtAddress address = peer->peer.address;
      address.port       = xReadBe16(body.data);
      if (btAddressValid(&address)) xBtAddDhtNode(peer->session, &address);
    }
    return xErrno_Ok;
  }
  if (type >= 21 && type <= 23 && peer->v2 && peer->torrent->meta)
    return btHashes(peer, type, body);
  return xErrno_InvalidArg;
}

static void resetInput(BtLink *peer) {
  free(peer->input);
  peer->input     = NULL;
  peer->input_len = peer->input_need = peer->prefix_len = 0;
}

xErrno xBtHandleRead(xBtSession handle, uint64_t now, xBtConnId id, const uint8_t *data, size_t len,
                     size_t *consumed) {
  if (!consumed) return xErrno_InvalidArg;
  *consumed      = 0;
  BtSession *s   = handle;
  xErrno     err = btTime(s, now);
  if (err || (!data && len)) return err ? err : xErrno_InvalidArg;
  BtLink *peer = btLink(s, id);
  if (!peer || peer->closing || !peer->connected) return xErrno_NotFound;
  if (peer->paused_input) return xErrno_Again;
  if (len && peer->handshake) peer->last_input = now;
  while (*consumed < len) {
    if (peer->handshake && peer->prefix_len < 4) {
      size_t n = BT_MIN(4 - peer->prefix_len, len - *consumed);
      memcpy(peer->prefix + peer->prefix_len, data + *consumed, n);
      *consumed += n;
      peer->prefix_len += n;
      if (peer->prefix_len < 4) break;
      peer->input_need = xReadBe32(peer->prefix);
      if (peer->input_need > BT_MAX_FRAME) {
        err = xErrno_InvalidArg;
        break;
      }
      if (!peer->input_need) {
        peer->prefix_len = 0;
        continue;
      }
    }
    size_t         n       = BT_MIN(peer->input_need - peer->input_len, len - *consumed);
    const uint8_t *payload = data + *consumed;
    if (peer->input || n < peer->input_need) {
      if (!peer->input) peer->input = malloc(peer->input_need);
      if (!peer->input) {
        err = xErrno_NoMemory;
        break;
      }
      memcpy(peer->input + peer->input_len, payload, n);
      payload = peer->input;
    }
    *consumed += n;
    peer->input_len += n;
    if (peer->input_len < peer->input_need) break;
    err = peer->handshake ? message(peer, payload, peer->input_len) : handshake(peer, payload);
    if (err == xErrno_Again) {
      if (!peer->input) {
        peer->input = malloc(peer->input_need);
        if (!peer->input) {
          err = xErrno_NoMemory;
          break;
        }
        memcpy(peer->input, payload, peer->input_need);
      }
      peer->paused_input = true;
      return xErrno_Again;
    }
    resetInput(peer);
    if (err || peer->closing) break;
  }
  if (err) btDisconnect(peer);
  return err;
}

static bool canUpload(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  if (!peer->remote_interested || !t->meta || !t->stats.available_bytes) return false;
  if (t->stats.state == xBtState_Completed ? !t->options.seed : !t->options.upload) return false;
  if (peer->unchoked) return true;
  unsigned slots = 0;
  BtLink  *other;
  xListForEachEntry(other, &peer->session->links,
                    link) if (!other->closing && other->unchoked)++ slots;
  return slots < peer->session->config.upload_slots;
}

void btDriveLink(BtLink *peer) {
  if (!peer->handshake || peer->closing) return;
  if (peer->paused_input) {
    xErrno err = message(peer, peer->input, peer->input_len);
    if (err == xErrno_Again) return;
    if (err) {
      btDisconnect(peer);
      return;
    }
    resetInput(peer);
    peer->paused_input = false;
    peer->resume_input = true;
  }
  if (peer->blocked || !xListEmpty(&peer->frames)) return;
  btDriveExtension(peer);
  if (!peer->torrent->meta || peer->closing) return;
  if (peer->torrent->proofs) btDriveHashes(peer);
  if (peer->closing) return;
  bool unchoke = canUpload(peer);
  if (unchoke != peer->unchoked && btMessage(peer, unchoke ? 1 : 0, 0)) {
    peer->unchoked = unchoke;
    if (!unchoke) btCancelUpload(peer, NULL);
  }
  if (peer->closing) return;
  bool interested = btInterested(peer);
  if (interested != peer->interested && btMessage(peer, interested ? 2 : 3, 0))
    peer->interested = interested;
  if (xListEmpty(&peer->frames)) btPick(peer);
}

void btLinkTimer(BtLink *peer, uint64_t *deadline, bool expire) {
  if (peer->closing) return;
  BtSession *s     = peer->session;
  uint64_t   limit = btAfter(peer->last_input, peer->handshake ? BT_IDLE : BT_HANDSHAKE_TIMEOUT);
  if (!xListEmpty(&peer->frames)) btDeadline(&limit, peer->write_expiry);
  if (peer->metadata_expiry) btDeadline(&limit, peer->metadata_expiry);
  if (peer->hash_expiry) btDeadline(&limit, peer->hash_expiry);
  if (expire && s->now >= limit) {
    btDisconnect(peer);
    return;
  }
  btDeadline(deadline, limit);
  if (!peer->handshake) return;
  if (xListEmpty(&peer->frames)) {
    if (expire && s->now >= peer->keepalive)
      queue(peer, 4);
    else
      btDeadline(deadline, peer->keepalive);
  }
  if (peer->pex_due && !peer->blocked && xListEmpty(&peer->frames))
    btDeadline(deadline, peer->pex_due);
  for (uint32_t i = 0; i < peer->window * 2; ++i) {
    BtRequest *r = &peer->requests[i];
    if (!r->generation || !r->sent) continue;
    if (expire && s->now >= r->expires) {
      if (r->retired) {
        btDisconnect(peer);
        return;
      }
      btWithdraw(peer, r, true);
    }
    btDeadline(deadline, r->expires);
  }
}
