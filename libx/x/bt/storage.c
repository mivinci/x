/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

#define BT_RECORD_HEADER 80u

// The resume record is an untrusted hint. Even a complete matching record
// never publishes a byte until the data has been re-read and verified.
static BtBuffer *snapshot(BtTorrent *t) {
  size_t    files  = t->meta->info.file_count;
  size_t    prefix = BT_RECORD_HEADER + files + t->bitfield_bytes;
  size_t    proof  = btProofSnapshot(t, NULL);
  BtBuffer *record = btBuffer(prefix + proof);
  if (!record) return NULL;
  uint8_t *p = record->data;
  memset(p, 0, BT_RECORD_HEADER);
  memcpy(p, "XBT1", 4);
  xWriteBe32(p + 4, t->meta->info.piece_count);
  xWriteBe32(p + 8, (uint32_t)files);
  xWriteBe64(p + 12, t->stats.checkpoint + 1);
  p[20] = (uint8_t)(t->v1.kind | t->v2.kind);
  memcpy(p + 21, t->v1.bytes, 20);
  memcpy(p + 41, t->v2.bytes, 32);
  memcpy(p + BT_RECORD_HEADER, t->selected, files);
  memcpy(p + BT_RECORD_HEADER + files, t->available, t->bitfield_bytes);
  if (proof) btProofSnapshot(t, p + prefix);
  return record;
}

static void restore(BtTorrent *t, BtSpan record) {
  uint32_t       files  = t->meta->info.file_count;
  size_t         prefix = BT_RECORD_HEADER + files + t->bitfield_bytes;
  const uint8_t *p      = record.data;
  if (record.len < prefix || memcmp(p, "XBT1", 4) ||
      xReadBe32(p + 4) != t->meta->info.piece_count || xReadBe32(p + 8) != files ||
      !xReadBe64(p + 12) || xReadBe64(p + 12) == UINT64_MAX || p[20] != (t->v1.kind | t->v2.kind) ||
      memcmp(p + 21, t->v1.bytes, 20) || memcmp(p + 41, t->v2.bytes, 32) ||
      memcmp(p + BT_RECORD_HEADER, t->selected, files))
    return;
  t->stats.checkpoint = xReadBe64(p + 12);
  memcpy(t->candidates, p + BT_RECORD_HEADER + files, t->bitfield_bytes);
  btProofRestore(t, (BtSpan){p + prefix, record.len - prefix});
}

static void dirtyStore(BtTorrent *t) {
  if (!t->persistent || t->checkpoint_needed) return;
  t->checkpoint_needed = true;
  uint64_t delay       = t->session->config.checkpoint_interval_ns;
  t->checkpoint_at     = delay ? btAfter(t->session->now, delay) : UINT64_MAX;
}

void btInvalidate(BtTorrent *t, uint32_t index) {
  if (!btTest(t->available, index)) return;
  xBtPiece plan;
  xBtMetainfoPiece(t->meta, index, &plan);
  btSet(t->available, index, false);
  t->stats.available_bytes -= plan.length;
  t->stats.wanted_available_bytes -= t->wanted[index];
  if (btTest(t->durable, index)) {
    btSet(t->durable, index, false);
    t->stats.durable_bytes -= plan.length;
  }
  t->dirty = true;
  dirtyStore(t);
  if (t->published && t->checking > index) t->checking = index;
  // A peer which saw the old bitfield must reconnect before requesting data.
  btDisconnectAll(t);
}

static void confirmSnapshot(BtTorrent *t, const BtWork *job) {
  const uint8_t *saved = job->info.src + BT_RECORD_HEADER + t->meta->info.file_count;
  for (uint32_t i = 0; i < t->meta->info.piece_count; ++i) {
    if (!btTest(saved, i) || !btTest(t->available, i) || btTest(t->durable, i)) continue;
    xBtPiece plan;
    xBtMetainfoPiece(t->meta, i, &plan);
    btSet(t->durable, i, true);
    t->stats.durable_bytes += plan.length;
  }
  t->stats.checkpoint = job->info.checkpoint;
  t->dirty            = true;
}

void btStorageError(BtTorrent *t, const BtWork *job, const xBtJobResult *result) {
  xBtError error     = btError(t, xBtErrorKind_Storage, result->status);
  error.system_error = result->system_error;
  error.file         = job->info.file;
  if (t->stats.state >= xBtState_Removing) {
    t->stats.error    = error;
    t->shutdown_error = true;
    t->dirty          = true;
    return;
  }
  btStop(t, xBtState_StorageError, error);
}

static BtWork *controlJob(BtTorrent *t, xBtJobKind kind, uint32_t ready) {
  if (!(ready & XBT_JOB(kind))) return NULL;
  BtBuffer *buffer = NULL;
  if (kind == xBtJobKind_Checkpoint) buffer = snapshot(t);
  if (kind == xBtJobKind_PrepareStore) {
    buffer = btBuffer(t->meta->info.file_count);
    if (buffer) memcpy(buffer->data, t->selected, buffer->size);
  }
  if (!buffer && (kind == xBtJobKind_Checkpoint || kind == xBtJobKind_PrepareStore)) {
    t->session->error = xErrno_NoMemory;
    return NULL;
  }
  BtWork *job = btJob(t, kind, buffer);
  btBufferRelease(buffer);
  if (!job) return NULL;
  if (kind == xBtJobKind_PrepareStore) {
    job->info.selected       = job->buffer->data;
    job->info.check_existing = t->options.check_existing;
  }
  if (kind == xBtJobKind_Checkpoint) {
    job->info.src        = job->buffer->data;
    job->info.len        = job->buffer->size;
    job->info.checkpoint = t->stats.checkpoint + 1;
    t->checkpoint_needed = false;
  }
  t->control_pending = true;
  return job;
}

static void controlDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  xBtJobKind kind    = job->info.kind;
  t->control_pending = false;
  bool removing      = t->stats.state >= xBtState_Removing;
  if (result->status == xErrno_Again) {
    // The previous checkpoint was already due. A rejected submission must
    // not postpone it by a fresh checkpoint interval.
    if (kind == xBtJobKind_Checkpoint) {
      t->checkpoint_needed = true;
      t->checkpoint_at     = t->session->now;
    }
    return;
  }
  if (kind == xBtJobKind_Checkpoint && result->status) dirtyStore(t);
  if (kind == xBtJobKind_CloseStore) t->prepared = false;
  if (result->status) {
    if (!removing || !job->cancel) btStorageError(t, job, result);
    return;
  }
  if (kind == xBtJobKind_PrepareStore) {
    t->prepared = true;
    if (removing) return;
    t->persistent = result->persistent;
    t->published  = result->published;
    restore(t, (BtSpan){result->data, result->len});
    // The record only certifies durability. Recovery may also find complete
    // pieces written between the last snapshot and an interrupted shutdown.
    t->scan = result->scan || result->published || t->options.check_existing;
    if (t->stats.state == xBtState_PreparingStore) btState(t, xBtState_Checking);
  } else if (kind == xBtJobKind_Checkpoint) {
    if (t->generation == job->generation)
      confirmSnapshot(t, job);
    else
      dirtyStore(t);
  } else if (kind == xBtJobKind_Publish) {
    t->published = true;
    if (t->stats.state != xBtState_Publishing) return;
    btState(t, xBtState_Completed);
    if (!t->options.seed) {
      btDiscoveryStop(t);
      btDisconnectAll(t);
    }
  }
}

static bool hasRoom(const BtTorrent *t, size_t bytes) {
  const BtSession *s = t->session;
  if (bytes > s->config.piece_bytes - s->active_bytes) return false;
  return s->torrent_count == 1 || !t->active_bytes || t->active_bytes < s->config.piece_bytes / 2;
}

// Preserve partial data across short disconnects. Revisit it only when a
// new reservation would otherwise stall, outside the request iteration that
// may have disconnected the last source. Frozen worker buffers stay pinned.
static bool reclaim(BtTorrent *t, size_t bytes) {
  BtSession *s = t->session;
  BtTorrent *owner;
  xListForEachEntry(owner, &s->torrents, link) {
    if (!owner->lost_source) continue;
    if (owner != t && bytes <= s->config.piece_bytes - s->active_bytes) continue;
    BtPiece *piece, *next;
    xListForEachEntrySafe(piece, next, &owner->pieces, link) {
      if (piece->stage != BT_RECEIVING || owner->rarity[piece->index]) continue;
      btDropPiece(owner, piece);
      if (hasRoom(t, bytes)) return true;
    }
    owner->lost_source = false;
  }
  return false;
}

BtPiece *btOpenPiece(BtTorrent *t, uint32_t index, bool restore_piece) {
  BtSession *s = t->session;
  xBtPiece   plan;
  if (xBtMetainfoPiece(t->meta, index, &plan)) return NULL;
  if (!hasRoom(t, plan.length) && !reclaim(t, plan.length)) return NULL;
  uint32_t blocks = btCeilDiv(plan.length, XBT_BLOCK_SIZE);
  BtPiece *piece  = calloc(1, sizeof(*piece) + blocks * sizeof(BtBlock));
  if (piece) piece->buffer = btBuffer(plan.length);
  if (!piece || !piece->buffer) {
    free(piece);
    s->error = xErrno_NoMemory;
    return NULL;
  }
  piece->generation    = btId(s);
  piece->index         = index;
  piece->plan          = plan;
  piece->stage         = restore_piece ? BT_RECHECK : BT_RECEIVING;
  piece->restore       = restore_piece;
  piece->durable       = restore_piece && t->persistent && btTest(t->candidates, index);
  piece->blocks        = blocks;
  piece->remaining     = blocks;
  piece->last_progress = s->now;
  ++t->stats.active_pieces;
  t->active_bytes += plan.length;
  s->active_bytes += plan.length;
  t->dirty = true;
  xListAddTail(&t->pieces, &piece->link);
  return piece;
}

void btDropPiece(BtTorrent *t, BtPiece *piece) {
  if (piece->stage == BT_RECEIVING) btRetireRequests(t, piece->generation);
  piece->stage = BT_RETIRED;
  if (piece->pending) return;
  t->active_bytes -= piece->plan.length;
  t->session->active_bytes -= piece->plan.length;
  --t->stats.active_pieces;
  t->dirty = true;
  xListDel(&piece->link);
  while (piece->retries) {
    BtRetry *retry = piece->retries;
    piece->retries = retry->next;
    free(retry);
  }
  btBufferRelease(piece->buffer);
  free(piece);
}

void btRetirePieces(BtTorrent *t, bool finish_writes) {
  BtPiece *piece, *next;
  xListForEachEntrySafe(piece, next, &t->pieces, link) {
    if (finish_writes && piece->stage == BT_WRITING) continue;
    if (piece->restore && piece->index < t->checking) t->checking = piece->index;
    btDropPiece(t, piece);
  }
}

void btPieceReady(BtTorrent *t, BtPiece *piece) {
  btSet(t->available, piece->index, true);
  t->stats.available_bytes += piece->plan.length;
  t->stats.wanted_available_bytes += t->wanted[piece->index];
  if (piece->durable) {
    btSet(t->durable, piece->index, true);
    t->stats.durable_bytes += piece->plan.length;
  } else {
    dirtyStore(t);
  }
  btWakeReads(t, piece);
  btAnnouncePiece(t, piece->index);
  btDropPiece(t, piece);
  btReprioritize(t);
}

static BtPiece *pieceFor(BtTorrent *t, uint64_t generation) {
  BtPiece *piece;
  xListForEachEntry(piece, &t->pieces, link) if (piece->generation == generation) return piece;
  return NULL;
}

static BtWork *pieceJob(BtTorrent *t, BtPiece *piece, uint32_t ready) {
  xBtJobKind kind;
  switch (piece->stage) {
  case BT_RECHECK:
    kind = xBtJobKind_StoreRead;
    break;
  case BT_WRITING:
    kind = xBtJobKind_StoreWrite;
    break;
  case BT_HASH:
    kind = xBtJobKind_HashPiece;
    break;
  default:
    return NULL;
  }
  if (!(ready & XBT_JOB(kind))) return NULL;
  if (piece->stage == BT_HASH && piece->pending) return NULL;
  if (piece->stage != BT_HASH && !piece->retries && piece->cursor == piece->plan.length)
    return NULL;
  BtWork *job = btJob(t, kind, piece->buffer);
  if (!job) return NULL;
  ++piece->pending;
  job->token      = piece->generation;
  job->info.piece = piece->index;
  if (kind == xBtJobKind_HashPiece) {
    job->info.src = piece->buffer->data;
    job->info.len = piece->plan.length;
    return job;
  }
  const BtMeta *meta   = t->meta;
  BtRetry      *retry  = piece->retries;
  uint32_t      cursor = retry ? retry->cursor : piece->cursor;
  uint64_t      offset = (uint64_t)piece->index * meta->info.piece_length + cursor;
  uint32_t      lo = piece->plan.first_file, hi = meta->info.file_count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (meta->files[mid].offset + meta->files[mid].length <= offset)
      lo = mid + 1;
    else
      hi = mid;
  }
  const xBtFile *file = &meta->files[lo];
  job->info.file      = lo;
  job->info.offset    = offset - file->offset;
  job->info.len = (size_t)BT_MIN(file->length - job->info.offset, piece->plan.length - cursor);
  uint8_t *data = piece->buffer->data + cursor;
  if (kind == xBtJobKind_StoreRead)
    job->info.dst = data;
  else
    job->info.src = data;
  if (retry) {
    piece->retries = retry->next;
    free(retry);
  } else {
    piece->cursor += (uint32_t)job->info.len;
  }
  return job;
}

static void hashDone(BtTorrent *t, BtPiece *piece, const xBtDigests *dg) {
  const BtMeta  *meta = t->meta;
  const uint8_t *hash = btExpectedHash(t, piece->index, piece->plan.first_file);
  bool           v1 = !meta->info.v1.kind || !memcmp(meta->pieces + piece->index * 20, dg->v1, 20);
  bool           v2 = !meta->info.v2.kind || (hash && !memcmp(hash, dg->v2, 32));
  if (!v1 || !v2) {
    ++t->stats.hash_failures;
    if (meta->info.v1.kind && meta->info.v2.kind && v1 != v2) {
      btStop(t, xBtState_Failed, btError(t, xBtErrorKind_InconsistentHybrid, xErrno_InvalidArg));
      return;
    }
    if (!piece->restore) {
      // Prefer a different source. A bad mixed piece does not establish
      // which peer was at fault, so keep all candidates eligible for retry.
      t->next_piece = piece->index;
      t->avoid_peer = piece->contributor;
    }
    btDropPiece(t, piece);
    return;
  }
  if (piece->restore) {
    btPieceReady(t, piece);
    return;
  }
  piece->stage  = BT_WRITING;
  piece->cursor = 0;
}

static void pieceDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  BtPiece *piece = pieceFor(t, job->token);
  if (!piece) return;
  --piece->pending;
  if (piece->stage == BT_RETIRED) {
    btDropPiece(t, piece);
    return;
  }
  if (result->status == xErrno_Again) {
    if (job->info.kind != xBtJobKind_HashPiece) {
      // Keep the exact rejected slice. Other non-overlapping writes may
      // already have finished, so rewinding a shared cursor would race them.
      BtRetry *retry = malloc(sizeof(*retry));
      if (!retry) {
        t->session->error = xErrno_NoMemory;
        return;
      }
      const uint8_t *slice = job->info.src ? job->info.src : job->info.dst;
      retry->cursor        = (uint32_t)(slice - piece->buffer->data);
      retry->next          = piece->retries;
      piece->retries       = retry;
    }
  } else if (result->status) {
    if (piece->restore && job->info.kind == xBtJobKind_StoreRead &&
        result->status == xErrno_NotFound) {
      btDropPiece(t, piece);
    } else {
      btStorageError(t, job, result);
    }
    return;
  } else if (job->info.kind == xBtJobKind_HashPiece) {
    hashDone(t, piece, &job->digests);
    return;
  }
  if (piece->pending || piece->retries) return;
  if (piece->cursor != piece->plan.length) return;
  if (piece->stage == BT_RECHECK)
    piece->stage = BT_HASH;
  else if (piece->stage == BT_WRITING)
    btPieceReady(t, piece);
}

void btStoreDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  if (job->read)
    btReadDone(t, job, result);
  else if (job->token)
    pieceDone(t, job, result);
  else
    controlDone(t, job, result);
}

static void recheck(BtTorrent *t) {
  if (!xListEmpty(&t->pieces)) return;
  while (t->checking < t->meta->info.piece_count) {
    uint32_t index = t->checking;
    if ((t->scan || btTest(t->candidates, index)) && t->wanted[index] &&
        !btTest(t->available, index)) {
      xBtPiece plan;
      xBtMetainfoPiece(t->meta, index, &plan);
      if (t->v2.kind && !btExpectedHash(t, index, plan.first_file)) {
        if (t->options.mode != xBtMode_OnDemand || t->published) return;
        ++t->checking;
        continue;
      }
      if (!btOpenPiece(t, index, true)) return;
      ++t->checking;
      return;
    }
    ++t->checking;
  }
  if (t->published && t->stats.wanted_available_bytes != t->stats.wanted_bytes) {
    // Recheck the read-only target on resume. Never schedule a download
    // into files that have already left the staging directory.
    t->checking = 0;
    btStop(t, xBtState_StorageError, btError(t, xBtErrorKind_Storage, xErrno_NotFound));
    return;
  }
  btState(t, t->published ? xBtState_Completed : xBtState_Active);
  if (t->published && !t->options.seed) btDiscoveryStop(t);
  if (!t->published && !t->stats.wanted_bytes && t->options.mode != xBtMode_OnDemand) dirtyStore(t);
  btProgress(t);
}

BtWork *btStoreJob(BtTorrent *t, uint32_t ready) {
  if (!t->meta) return NULL;
  if (t->stats.state == xBtState_PreparingStore && !t->control_pending)
    return controlJob(t, xBtJobKind_PrepareStore, ready);
  if (!t->prepared) return NULL;
  if (t->stats.state == xBtState_Checking) recheck(t);
  xBtState state = t->stats.state;
  if (state == xBtState_Active || state == xBtState_Checking || state == xBtState_Pausing) {
    BtPiece *piece;
    xListForEachEntry(piece, &t->pieces, link) {
      BtWork *job = pieceJob(t, piece, ready);
      if (job) return job;
    }
  }
  bool final =
    state == xBtState_Publishing || state == xBtState_Pausing || state == xBtState_Removing;
  uint32_t pending = state == xBtState_Publishing ? t->jobs - t->network_jobs : t->jobs;
  if (final && (pending || !xListEmpty(&t->pieces))) return NULL;
  if (!t->control_pending) {
    if (t->checkpoint_needed && !t->shutdown_error &&
        (final || (state == xBtState_Active && t->session->now >= t->checkpoint_at)))
      return controlJob(t, xBtJobKind_Checkpoint, ready);
    if (state == xBtState_Publishing) return controlJob(t, xBtJobKind_Publish, ready);
    if (state == xBtState_Removing) return controlJob(t, xBtJobKind_CloseStore, ready);
  }
  if ((state == xBtState_Active || state == xBtState_Checking || state == xBtState_Completed) &&
      (ready & XBT_JOB(xBtJobKind_StoreRead)))
    return btReadJob(t);
  return NULL;
}
