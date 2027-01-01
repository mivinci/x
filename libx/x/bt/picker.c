/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

static BtPiece *active(BtTorrent *t, uint32_t index) {
  BtPiece *piece;
  xListForEachEntry(piece, &t->pieces, link) if (piece->index == index) return piece;
  return NULL;
}

static bool waiting(const BtRead *read, const BtTorrent *t) {
  return !read->ready && !read->upload && read->result.torrent == t->stats.id;
}

static uint32_t prefetchEnd(const BtTorrent *t, const BtRead *read) {
  const xBtFile *file  = &t->meta->files[read->file];
  uint64_t       end   = read->offset + read->range.length;
  uint64_t       extra = BT_MIN(t->session->config.prefetch_bytes, file->length - end);
  return (uint32_t)((file->offset + end + extra - 1) / t->meta->info.piece_length);
}

bool btWanted(BtTorrent *t, uint32_t index) {
  if (!t->wanted[index] || btTest(t->available, index)) return false;
  if (t->options.mode != xBtMode_OnDemand) return true;
  BtRead *read;
  xListForEachEntry(read, &t->session->reads, link) if (waiting(read, t) &&
                                                        index >= read->range.piece &&
                                                        index <= prefetchEnd(t, read)) return true;
  return false;
}

uint32_t btUrgent(BtTorrent *t, const BtLink *peer) {
  BtRead  *read;
  uint64_t deadline = UINT64_MAX;
  uint32_t best     = UINT32_MAX;
  xListForEachEntry(read, &t->session->reads, link) {
    if (!waiting(read, t)) continue;
    uint32_t index = read->range.piece;
    if (btTest(t->available, index) || (peer && !btTest(peer->available, index))) continue;
    uint64_t due = read->due ? read->due : UINT64_MAX - 1;
    if (best == UINT32_MAX || due < deadline) {
      deadline = due;
      best     = index;
    }
  }
  return best;
}

void btReprioritize(BtTorrent *t) {
  if (t->options.mode != xBtMode_OnDemand) return;
  BtPiece *piece, *next;
  xListForEachEntrySafe(piece, next, &t->pieces,
                        link) if (piece->stage == BT_RECEIVING && !btWanted(t, piece->index))
    btDropPiece(t, piece);
}

static bool eligible(BtLink *peer, uint32_t index) {
  BtTorrent *t = peer->torrent;
  if (!btTest(peer->available, index) || !btWanted(t, index)) return false;
  if (t->avoid_peer == peer->id && t->rarity[index] > 1) return false;
  if (!t->v2.kind) return true;
  xBtPiece plan;
  xBtMetainfoPiece(t->meta, index, &plan);
  return btExpectedHash(t, index, plan.first_file) != NULL;
}

bool btInterested(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  if (t->stats.state != xBtState_Active || !peer->available) return false;
  if (t->stats.wanted_available_bytes == t->stats.wanted_bytes) return false;
  if (t->options.mode == xBtMode_OnDemand) return btUrgent(t, peer) != UINT32_MAX;
  // Within a connection our verified bitmap only grows. New HAVE messages
  // and the initial bitfield rewind this hint when they add earlier pieces.
  while (peer->interest_cursor < t->meta->info.piece_count) {
    uint32_t i = peer->interest_cursor;
    if (btTest(peer->available, i) && t->wanted[i] && !btTest(t->available, i)) return true;
    ++peer->interest_cursor;
  }
  return false;
}

static BtRequest *lookupRequest(BtLink *peer, xBtRange range) {
  for (unsigned i = 0; i < peer->window * 2; ++i) {
    BtRequest *r = &peer->requests[i];
    if (r->generation && r->range.piece == range.piece && r->range.begin == range.begin) return r;
  }
  return NULL;
}

static void releaseSlot(BtLink *peer, BtRequest *request) {
  BtTorrent *t     = peer->torrent;
  BtPiece   *piece = active(t, request->range.piece);
  if (piece && piece->generation == request->generation) {
    BtBlock *block = &piece->block[request->range.begin / XBT_BLOCK_SIZE];
    if (block->pending) --block->pending;
  }
  --peer->outstanding;
  --t->stats.requests;
  t->dirty = true;
}

void btWithdraw(BtLink *peer, BtRequest *request, bool cancel) {
  if (!request->generation || request->retired) return;
  releaseSlot(peer, request);
  if (!request->sent) {
    BtFrame *frame;
    xListForEachEntry(frame, &peer->frames, link) {
      if (frame->request != request) continue;
      if (frame->pos) break;
      peer->queued -= frame->size;
      xListDel(&frame->link);
      free(frame);
      memset(request, 0, sizeof(*request));
      return;
    }
  }
  // The wire format has no request ID. Reserve this tuple until its late
  // reply arrives or the connection is retired. Never reuse it on a timer.
  request->retired = true;
  request->expires = btAfter(peer->session->now, peer->session->config.request_timeout_ns);
  if (cancel && !peer->closing) btSendRange(peer, 8, request->range, NULL);
}

void btRetireRequests(BtTorrent *t, uint64_t generation) {
  BtLink *peer;
  xListForEachEntry(peer, &t->session->links, link) {
    if (peer->torrent != t || peer->closing) continue;
    for (unsigned i = 0; i < peer->window * 2; ++i) {
      BtRequest *r = &peer->requests[i];
      if (r->generation == generation) btWithdraw(peer, r, true);
    }
  }
}

static bool requestBlock(BtLink *peer, BtPiece *piece, bool duplicate) {
  if (piece->stage != BT_RECEIVING) return false;
  for (uint32_t i = 0; i < piece->blocks; ++i) {
    BtBlock *block = &piece->block[i];
    if (block->received || block->pending != (unsigned)duplicate) continue;
    uint32_t begin = i * XBT_BLOCK_SIZE;
    xBtRange range = {piece->index, begin, BT_MIN(XBT_BLOCK_SIZE, piece->plan.length - begin)};
    if (lookupRequest(peer, range)) continue;
    for (uint32_t j = 0; j < peer->window * 2; ++j) {
      BtRequest *request = &peer->requests[j];
      if (request->generation) continue;
      if (!btSendRange(peer, 6, range, request)) return false;
      request->range      = range;
      request->generation = piece->generation;
      ++block->pending;
      ++peer->outstanding;
      ++peer->torrent->stats.requests;
      peer->torrent->dirty = true;
      return true;
    }
    btDisconnect(peer);
    return false;
  }
  return false;
}

static bool newPiece(BtLink *peer, uint32_t index) {
  BtTorrent *t     = peer->torrent;
  BtPiece   *piece = btOpenPiece(t, index, false);
  if (!piece) return false;
  if (requestBlock(peer, piece, false)) return true;
  btDropPiece(t, piece);
  return false;
}

static bool background(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  BtPiece   *piece;
  xListForEachEntry(piece, &t->pieces, link) {
    if (btTest(peer->available, piece->index) && requestBlock(peer, piece, false)) return true;
  }
  BtRead *read;
  xListForEachEntry(read, &t->session->reads, link) {
    if (!waiting(read, t)) continue;
    uint32_t end = prefetchEnd(t, read);
    for (uint32_t i = read->range.piece; i <= end; ++i)
      if (eligible(peer, i) && !active(t, i) && newPiece(peer, i)) return true;
  }
  if (t->options.mode != xBtMode_OnDemand) {
    uint32_t count = t->meta->info.piece_count;
    uint32_t best  = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t index = (t->next_piece + i) % count;
      if (!eligible(peer, index) || active(t, index)) continue;
      if (best == UINT32_MAX || t->rarity[index] < t->rarity[best]) best = index;
      if (t->rarity[best] == 1) break;
    }
    if (best != UINT32_MAX && newPiece(peer, best)) {
      t->next_piece = (best + 1) % count;
      return true;
    }
  }
  // Endgame is bounded to two different peers and only after progress stalls.
  xListForEachEntry(piece, &t->pieces, link) {
    if (peer->session->now - piece->last_progress < peer->session->config.request_timeout_ns / 2)
      continue;
    if (btTest(peer->available, piece->index) && requestBlock(peer, piece, true)) return true;
  }
  return false;
}

bool btPick(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  if (peer->remote_choked || !peer->interested || peer->outstanding >= peer->request_limit ||
      t->stats.state != xBtState_Active)
    return false;
  uint32_t index = btUrgent(t, peer);
  if (index != UINT32_MAX && t->urgent_turns < 8 && eligible(peer, index)) {
    BtPiece *piece = active(t, index);
    if (piece ? requestBlock(peer, piece, false) : newPiece(peer, index)) {
      ++t->urgent_turns;
      return true;
    }
  }
  t->urgent_turns = 0;
  return background(peer);
}

xErrno btReject(BtLink *peer, xBtRange range) {
  BtRequest *request = lookupRequest(peer, range);
  if (!request || !request->sent || range.length != request->range.length) return xErrno_InvalidArg;
  if (!request->retired) releaseSlot(peer, request);
  memset(request, 0, sizeof(*request));
  return xErrno_Ok;
}

xErrno btReceiveBlock(BtLink *peer, uint32_t index, uint32_t begin, BtSpan bytes) {
  BtTorrent *t       = peer->torrent;
  xBtRange   range   = {index, begin, (uint32_t)bytes.len};
  BtRequest *request = lookupRequest(peer, range);
  if (!request || !request->sent || bytes.len != request->range.length) return xErrno_InvalidArg;
  t->stats.wire_received += bytes.len;
  t->dirty = true;
  if (request->retired) {
    memset(request, 0, sizeof(*request));
    return xErrno_Ok;
  }
  BtPiece *piece = active(t, index);
  if (!piece || piece->generation != request->generation || piece->stage != BT_RECEIVING)
    return xErrno_InvalidState;
  releaseSlot(peer, request);
  memset(request, 0, sizeof(*request));
  BtBlock *block = &piece->block[begin / XBT_BLOCK_SIZE];
  if (block->received) return xErrno_Ok;
  block->received = true;
  memcpy(piece->buffer->data + begin, bytes.data, bytes.len);
  piece->contributor   = peer->id;
  piece->last_progress = peer->session->now;
  if (block->pending) {
    BtLink *other;
    xListForEachEntry(other, &peer->session->links, link) {
      if (other == peer || other->torrent != t || other->closing) continue;
      BtRequest *copy = lookupRequest(other, range);
      if (copy && copy->generation == piece->generation) btWithdraw(other, copy, true);
    }
  }
  if (!--piece->remaining) {
    piece->stage = BT_HASH;
    btRetireRequests(t, piece->generation);
  }
  return xErrno_Ok;
}
