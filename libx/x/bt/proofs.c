/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

#define BT_HASH_BATCH  512u
#define BT_HASH_HEADER 48u

typedef struct {
  uint32_t   count;
  uint32_t   width;
  BtBuffer **chunks;
} BtLayer;

typedef struct {
  BtHashRange range;
  xBtConnId   peer;
  BtBuffer   *bytes;
  bool        busy;
  bool        loaded;
} BtProofTask;

struct BtProofs {
  BtLayer    *layers;
  uint32_t    missing;
  uint32_t    cursor;
  BtHashRange next;
  BtProofTask incoming;
  BtProofTask outgoing;
  xBtConnId   fetching;
};

static uint32_t pieceLevel(const BtMeta *meta) {
  return btLog2(meta->info.piece_length / XBT_BLOCK_SIZE);
}

static uint32_t uncles(BtHashRange range) {
  uint32_t folded = btLog2(range.count);
  return range.proof + 1 > folded ? range.proof + 1 - folded : 0;
}

static BtHashRange requestRange(const BtTorrent *t, uint32_t file, uint32_t index) {
  const BtLayer *layer = &t->proofs->layers[file];
  uint32_t       batch = BT_MIN(layer->width, BT_HASH_BATCH);
  return (BtHashRange){file, pieceLevel(t->meta), index / batch * batch, batch,
                       btLog2(layer->width) - 1};
}

static void reset(BtProofTask *task) {
  btBufferRelease(task->bytes);
  *task = (BtProofTask){0};
}

void btResetProofs(BtTorrent *t) {
  if (!t->proofs) return;
  reset(&t->proofs->incoming);
  reset(&t->proofs->outgoing);
  t->proofs->fetching   = 0;
  t->proofs->next.count = 0;
  t->proof_deadline     = 0;
}

void btProofPeerLost(BtLink *peer) {
  BtProofs *proofs = peer->torrent->proofs;
  if (!proofs) return;
  if (proofs->fetching == peer->id) proofs->fetching = 0;
  if (proofs->outgoing.peer == peer->id) reset(&proofs->outgoing);
}

xErrno btInitProofs(BtTorrent *t) {
  if (!t->meta->info.v2.kind) return xErrno_Ok;
  BtMeta *meta = t->meta;
  t->proofs    = calloc(1, sizeof(*t->proofs));
  if (!t->proofs) return xErrno_NoMemory;
  t->proofs->layers = calloc(meta->info.file_count, sizeof(BtLayer));
  if (!t->proofs->layers) return xErrno_NoMemory;
  for (uint32_t i = 0; i < meta->info.file_count; ++i) {
    BtLayer *layer = &t->proofs->layers[i];
    layer->count   = btCeilDiv(meta->files[i].length, meta->info.piece_length);
    layer->width   = btPowerOfTwo(layer->count);
    if (layer->count <= 1 || meta->layers[i]) continue;
    uint32_t chunks = btCeilDiv(layer->count, BT_HASH_BATCH);
    layer->chunks   = calloc(chunks, sizeof(*layer->chunks));
    if (!layer->chunks) return xErrno_NoMemory;
    t->proofs->missing += chunks;
  }
  return xErrno_Ok;
}

void btFreeProofs(BtTorrent *t) {
  if (!t->proofs) return;
  btResetProofs(t);
  if (t->proofs->layers) {
    for (uint32_t i = 0; i < t->meta->info.file_count; ++i) {
      BtLayer *layer = &t->proofs->layers[i];
      if (!layer->chunks) continue;
      for (uint32_t j = 0; j < btCeilDiv(layer->count, BT_HASH_BATCH); ++j)
        btBufferRelease(layer->chunks[j]);
      free(layer->chunks);
    }
    free(t->proofs->layers);
  }
  free(t->proofs);
}

const uint8_t *btExpectedHash(BtTorrent *t, uint32_t piece, xBtFileId file) {
  const uint8_t *known = btExpectedV2(t->meta, piece, file);
  if (known || !t->proofs) return known;
  BtLayer *layer = &t->proofs->layers[file];
  uint32_t i     = piece - (uint32_t)(t->meta->files[file].offset / t->meta->info.piece_length);
  if (!layer->chunks || i >= layer->count) return NULL;
  const BtBuffer *chunk = layer->chunks[i / BT_HASH_BATCH];
  return chunk ? chunk->data + 32 * (i % BT_HASH_BATCH) : NULL;
}

static void encode(uint8_t *out, const BtMeta *meta, BtHashRange range) {
  memcpy(out, meta->files[range.file].root, 32);
  xWriteBe32(out + 32, range.layer);
  xWriteBe32(out + 36, range.index);
  xWriteBe32(out + 40, range.count);
  xWriteBe32(out + 44, range.proof);
}

static bool needProof(BtTorrent *t, uint32_t index, BtHashRange *out) {
  if (!t->wanted[index] || btTest(t->available, index)) return false;
  xBtPiece plan;
  xBtMetainfoPiece(t->meta, index, &plan);
  if (btExpectedHash(t, index, plan.first_file)) return false;
  const xBtFile *file  = &t->meta->files[plan.first_file];
  uint32_t       start = (uint32_t)(file->offset / t->meta->info.piece_length);
  *out                 = requestRange(t, plan.first_file, index - start);
  return true;
}

static bool nextProof(BtTorrent *t, BtHashRange *range) {
  BtRead *read;
  xListForEachEntry(read, &t->session->reads, link) {
    if (read->result.torrent == t->stats.id && !read->upload && !read->ready &&
        needProof(t, read->range.piece, range))
      return true;
  }
  if (t->options.mode == xBtMode_OnDemand && !t->published) return false;
  // Accepted proofs live as long as the torrent. Skip the verified prefix
  // once instead of scanning the whole file table for every peer and block.
  uint32_t *cursor = &t->proofs->cursor;
  while (*cursor < t->meta->info.piece_count) {
    if (needProof(t, *cursor, range)) return true;
    ++*cursor;
  }
  return false;
}

void btPlanHashes(BtTorrent *t) {
  BtProofs *proofs = t->proofs;
  if (!proofs || !proofs->missing || !t->prepared || !btOnline(t)) return;
  if (!nextProof(t, &proofs->next)) {
    proofs->next.count = 0;
    t->proof_deadline  = 0;
    return;
  }
  if (!t->proof_deadline) t->proof_deadline = btAfter(t->session->now, 90 * BT_SECOND);
}

void btExpireHashes(BtTorrent *t) {
  t->proof_deadline = 0;
  xBtError error    = btError(t, xBtErrorKind_HashesUnavailable, xErrno_Timeout);
  if (t->options.mode != xBtMode_OnDemand || t->published) {
    btStop(t, xBtState_StorageError, error);
    return;
  }
  // On-demand waiters have independent verification prerequisites. Leave
  // other files readable and allow a new read to try again.
  BtRead *read;
  xListForEachEntry(read, &t->session->reads, link) {
    BtHashRange range;
    if (read->result.torrent != t->stats.id || read->ready || read->upload ||
        !needProof(t, read->range.piece, &range))
      continue;
    read->ready        = true;
    read->result.error = error;
  }
  btReprioritize(t);
}

void btDriveHashes(BtLink *peer) {
  BtTorrent *t      = peer->torrent;
  BtProofs  *proofs = t->proofs;
  if (!proofs->next.count || proofs->fetching || proofs->incoming.bytes || !btOnline(t)) return;
  if (!peer->v2) {
    if (peer->outgoing && !peer->upgrade) btRetryHybrid(peer);
    return;
  }
  BtHashRange range = proofs->next;
  BtFrame    *frame = btMessage(peer, 21, BT_HASH_HEADER);
  if (!frame) return;
  encode(frame->data + 5, t->meta, range);
  peer->hash_request = range;
  peer->hash_expiry  = btAfter(peer->session->now, peer->session->config.request_timeout_ns);
  proofs->fetching   = peer->id;
}

static xErrno verify(const BtMeta *meta, BtHashRange range, const BtBuffer *buffer) {
  const uint8_t *data = buffer->data;
  uint8_t        hash[32];
  xErrno         err   = btLayerRoot(data, range.count, range.layer, hash);
  uint32_t       index = range.index / range.count;
  data += range.count * 32;
  for (uint32_t i = 0; !err && i < uncles(range); ++i) {
    err = index & 1 ? btHashPair(data, hash, hash) : btHashPair(hash, data, hash);
    index >>= 1;
    data += 32;
  }
  if (err) return err;
  return memcmp(hash, meta->files[range.file].root, 32) ? xErrno_InvalidArg : xErrno_Ok;
}

xErrno btVerifyHashes(BtWork *job) {
  if (!job->leaf_read) return verify(job->info.metainfo, job->hashes, job->buffer);
  if (!job->extra) return xErrno_NoMemory;
  return btBlockHashes(job->buffer->data, job->buffer->size, job->extra->data);
}

static xErrno reply(BtLink *peer, BtHashRange range, const uint8_t *hashes, bool ok) {
  size_t   size  = ok ? 32u * (range.count + uncles(range)) : 0;
  BtFrame *frame = btMessage(peer, ok ? 22 : 23, BT_HASH_HEADER + size);
  if (!frame) return xErrno_Busy;
  encode(frame->data + 5, peer->torrent->meta, range);
  if (size) memcpy(frame->data + 5 + BT_HASH_HEADER, hashes, size);
  return xErrno_Ok;
}

// Look up a subtree on the piece layer. For a partially downloaded file,
// uncles outside our chunk are taken from that chunk's authenticated proof.
static bool subtree(BtTorrent *t, uint32_t file, uint32_t index, uint32_t width, uint32_t anchor,
                    uint8_t *out) {
  const BtLayer *layer = &t->proofs->layers[file];
  uint32_t       base  = pieceLevel(t->meta);
  if (index >= layer->count) return !btZeroHash(base + btLog2(width), out);
  if (layer->chunks && width >= BT_HASH_BATCH) {
    BtBuffer *chunk = layer->chunks[anchor / BT_HASH_BATCH];
    if (!chunk) return false;
    size_t offset = BT_HASH_BATCH + btLog2(width / BT_HASH_BATCH);
    if (offset >= chunk->size / 32) return false;
    memcpy(out, chunk->data + 32 * offset, 32);
    return true;
  }
  uint32_t       first  = (uint32_t)(t->meta->files[file].offset / t->meta->info.piece_length);
  const uint8_t *hashes = btExpectedHash(t, first + index, file);
  if (!hashes) return false;
  uint32_t count = BT_MIN(layer->count - index, width);
  if (btLayerRoot(hashes, count, base, out)) return false;
  uint32_t span = btPowerOfTwo(count);
  while (span < width) {
    uint8_t zero[32];
    if (btZeroHash(base + btLog2(span), zero) || btHashPair(out, zero, out)) return false;
    span *= 2;
  }
  return true;
}

static bool buildReply(BtTorrent *t, BtHashRange range, const uint8_t *leaves, uint8_t *out) {
  const uint32_t base   = pieceLevel(t->meta);
  const uint32_t blocks = 1u << base;
  uint32_t       anchor = range.index >> (base - range.layer);
  if (leaves) {
    uint32_t offset = range.count < blocks ? range.index % blocks : 0;
    memcpy(out, leaves + 32 * offset, range.count * 32);
  } else {
    for (uint32_t i = 0; i < range.count; ++i)
      if (!subtree(t, range.file, range.index + i, 1, anchor, out + i * 32)) return false;
  }
  out += range.count * 32;
  uint32_t width = range.count;
  for (uint32_t i = 0; i < uncles(range); ++i) {
    uint32_t sibling = (range.index / width ^ 1u) * width;
    if (range.layer == 0 && width < blocks) {
      if (!leaves || btLayerRoot(leaves + 32 * (sibling % blocks), width, 0, out)) return false;
    } else {
      uint32_t scale = range.layer == 0 ? blocks : 1;
      if (!subtree(t, range.file, sibling / scale, width / scale, anchor, out)) return false;
    }
    out += 32;
    width *= 2;
  }
  return true;
}

static xErrno serve(BtLink *peer, BtHashRange range) {
  BtTorrent     *t     = peer->torrent;
  const BtMeta  *meta  = t->meta;
  const xBtFile *file  = &meta->files[range.file];
  uint32_t       base  = pieceLevel(meta);
  uint32_t       depth = file->length <= meta->info.piece_length
                           ? btLog2(btPowerOfTwo(btCeilDiv(file->length, XBT_BLOCK_SIZE)))
                           : base + btLog2(t->proofs->layers[range.file].width);
  uint64_t       width = UINT64_C(1) << depth;
  if ((range.layer && range.layer != base) || range.count < 2 || range.count > BT_HASH_BATCH ||
      (range.count & (range.count - 1)) || range.index % range.count ||
      range.count > (width >> range.layer) || range.index > (width >> range.layer) - range.count ||
      range.proof >= depth - range.layer)
    return reply(peer, range, NULL, false);
  if (range.layer == base) {
    uint8_t hashes[(BT_HASH_BATCH + 32) * 32];
    bool    ok = buildReply(t, range, NULL, hashes);
    return reply(peer, range, hashes, ok);
  }
  BtProofTask *out    = &t->proofs->outgoing;
  uint32_t     blocks = 1u << base;
  uint32_t     first  = range.index / blocks * blocks;
  uint32_t     span   = BT_MAX(blocks, range.count);
  uint64_t     offset = (uint64_t)first * XBT_BLOCK_SIZE;
  if (out->bytes || offset >= file->length || !t->prepared ||
      !(t->options.upload || t->options.seed))
    return reply(peer, range, NULL, false);
  size_t   len   = (size_t)BT_MIN(file->length - offset, (uint64_t)span * XBT_BLOCK_SIZE);
  uint32_t index = (uint32_t)((file->offset + offset) / meta->info.piece_length);
  for (uint32_t i = 0; i < btCeilDiv(len, meta->info.piece_length); ++i)
    if (!btTest(t->available, index + i)) return reply(peer, range, NULL, false);
  out->bytes = btBuffer(len);
  if (!out->bytes) return xErrno_NoMemory;
  out->peer  = peer->id;
  out->range = range;
  return xErrno_Ok;
}

xErrno btHashes(BtLink *peer, uint8_t type, BtSpan body) {
  if (body.len < BT_HASH_HEADER || (type != 22 && body.len != BT_HASH_HEADER))
    return xErrno_InvalidArg;
  BtTorrent     *t = peer->torrent;
  const uint8_t *p = body.data;
  if (type == 21) {
    uint32_t file = 0;
    for (; file < t->meta->info.file_count; ++file) {
      const uint8_t *root = t->meta->files[file].root;
      if (root && !memcmp(root, p, 32)) break;
    }
    if (file == t->meta->info.file_count) {
      BtFrame *frame = btMessage(peer, 23, BT_HASH_HEADER);
      if (!frame) return xErrno_Busy;
      memcpy(frame->data + 5, p, BT_HASH_HEADER);
      return xErrno_Ok;
    }
    BtHashRange range = {file, xReadBe32(p + 32), xReadBe32(p + 36), xReadBe32(p + 40),
                         xReadBe32(p + 44)};
    return serve(peer, range);
  }
  if (!peer->hash_expiry || t->proofs->fetching != peer->id) return xErrno_InvalidArg;
  uint8_t header[BT_HASH_HEADER];
  encode(header, t->meta, peer->hash_request);
  if (memcmp(header, p, BT_HASH_HEADER)) return xErrno_InvalidArg;
  peer->hash_expiry   = 0;
  t->proofs->fetching = 0;
  if (type == 23) return xErrno_NotFound;
  BtHashRange range = peer->hash_request;
  size_t      size  = (range.count + uncles(range)) * 32;
  if (body.len != BT_HASH_HEADER + size) return xErrno_InvalidArg;
  BtProofTask *task = &t->proofs->incoming;
  task->bytes       = btBuffer(size);
  if (!task->bytes) return xErrno_NoMemory;
  memcpy(task->bytes->data, p + BT_HASH_HEADER, size);
  task->range = range;
  task->peer  = peer->id;
  return xErrno_Ok;
}

BtWork *btHashJob(BtTorrent *t, uint32_t ready) {
  if (!t->proofs) return NULL;
  BtProofTask *in      = &t->proofs->incoming;
  BtProofTask *out     = &t->proofs->outgoing;
  bool         serving = false;
  xBtJobKind   kind    = xBtJobKind_VerifyHashes;
  BtProofTask *task    = in;
  if (!in->bytes || in->busy || !(ready & XBT_JOB(kind))) {
    if (!out->bytes || out->busy) return NULL;
    serving = true;
    task    = out;
    if (!out->loaded) kind = xBtJobKind_StoreRead;
    if (!(ready & XBT_JOB(kind))) return NULL;
  }
  BtWork *job = btJob(t, kind, task->bytes);
  if (!job) return NULL;
  task->busy     = true;
  job->hashes    = task->range;
  job->leaf_read = serving;
  job->info.len  = task->bytes->size;
  if (kind == xBtJobKind_StoreRead) {
    job->info.conn   = task->peer;
    job->info.file   = task->range.file;
    job->info.offset = ((uint64_t)task->range.index * XBT_BLOCK_SIZE / t->meta->info.piece_length) *
                       t->meta->info.piece_length;
    job->info.dst = task->bytes->data;
  } else {
    job->info.src = task->bytes->data;
    if (serving) {
      size_t leaves = BT_MAX(task->range.count, t->meta->info.piece_length / XBT_BLOCK_SIZE);
      job->extra    = btBuffer(leaves * 32);
      if (job->extra)
        memset(job->extra->data, 0, job->extra->size);
      else
        t->session->error = xErrno_NoMemory;
    }
  }
  return job;
}

void btHashesDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  BtProofTask *task = job->leaf_read ? &t->proofs->outgoing : &t->proofs->incoming;
  if (task->bytes != job->buffer) return;
  task->busy = false;
  if (result->status == xErrno_Again) return;
  BtLink     *peer  = btLink(t->session, task->peer);
  BtHashRange range = task->range;
  if (job->leaf_read) {
    if (!result->status && job->info.kind == xBtJobKind_StoreRead) {
      task->loaded = true;
      return;
    }
    if (peer) {
      uint8_t hashes[(BT_HASH_BATCH + 32) * 32];
      bool    ok = !result->status && buildReply(t, range, job->extra->data, hashes);
      if (reply(peer, range, hashes, ok)) btDisconnect(peer);
    }
  } else if (result->status) {
    if (peer) btDisconnect(peer);
  } else {
    BtLayer *layer                             = &t->proofs->layers[range.file];
    layer->chunks[range.index / BT_HASH_BATCH] = task->bytes;
    --t->proofs->missing;
    t->proofs->next.count = 0;
    task->bytes           = NULL;
    t->proof_deadline     = 0;
  }
  reset(task);
}

size_t btProofSnapshot(BtTorrent *t, uint8_t *out) {
  if (!t->proofs) return 0;
  size_t size = 0;
  for (uint32_t i = 0; i < t->meta->info.file_count; ++i) {
    BtLayer *layer = &t->proofs->layers[i];
    if (!layer->chunks) continue;
    for (uint32_t j = 0; j < btCeilDiv(layer->count, BT_HASH_BATCH); ++j) {
      const BtBuffer *chunk = layer->chunks[j];
      if (!chunk) continue;
      if (out) {
        xWriteBe32(out + size, i);
        xWriteBe32(out + size + 4, j);
        memcpy(out + size + 8, chunk->data, chunk->size);
      }
      size += 8 + chunk->size;
    }
  }
  return size;
}

void btProofRestore(BtTorrent *t, BtSpan input) {
  if (!t->proofs) return;
  while (input.len >= 8) {
    uint32_t file = xReadBe32(input.data);
    uint32_t slot = xReadBe32(input.data + 4);
    if (file >= t->meta->info.file_count) return;
    BtLayer *layer = &t->proofs->layers[file];
    if (!layer->chunks || slot >= btCeilDiv(layer->count, BT_HASH_BATCH)) return;
    BtHashRange range = requestRange(t, file, slot * BT_HASH_BATCH);
    size_t      size  = (range.count + uncles(range)) * 32;
    if (size > input.len - 8) return;
    if (!layer->chunks[slot]) {
      BtBuffer *chunk = btBuffer(size);
      if (!chunk) return;
      memcpy(chunk->data, input.data + 8, size);
      if (!verify(t->meta, range, chunk)) {
        layer->chunks[slot] = chunk;
        --t->proofs->missing;
      } else
        btBufferRelease(chunk);
    }
    input.data += size + 8;
    input.len -= size + 8;
  }
}
