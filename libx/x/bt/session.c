/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

#include <x/crypto/sha256.h>

void xBtConfigInit(xBtConfig *config) {
  if (!config) return;
  *config = (xBtConfig){
    .max_torrents           = 32,
    .max_connections        = 80,
    .max_candidates         = 512,
    .max_jobs               = 64,
    .max_reads              = 128,
    .request_window         = 16,
    .upload_slots           = 4,
    .piece_bytes            = 32u * 1024u * 1024u,
    .read_bytes             = 4u * 1024u * 1024u,
    .send_bytes             = 256u * 1024u,
    .metadata_bytes         = XBT_MAX_METADATA,
    .prefetch_bytes         = 512u * 1024u,
    .request_timeout_ns     = 30 * BT_SECOND,
    .checkpoint_interval_ns = 30 * BT_SECOND,
  };
}

xErrno xBtCreate(const xBtConfig *config, xBtSession *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!config || !config->max_torrents || !config->max_connections ||
      config->max_connections > UINT16_MAX || !config->max_candidates ||
      config->max_candidates > 65536 || !config->max_jobs || !config->max_reads ||
      !config->request_window || config->request_window > BT_MAX_WINDOW || !config->piece_bytes ||
      !config->read_bytes || config->send_bytes < XBT_BLOCK_SIZE + 13 ||
      config->metadata_bytes > XBT_MAX_METADATA || !config->metadata_bytes ||
      !config->request_timeout_ns)
    return xErrno_InvalidArg;
  uint8_t digest[32];
  xErrno  err = xSha256(config->seed, sizeof(config->seed), digest);
  if (err) return err;
  BtSession *s = calloc(1, sizeof(*s));
  if (!s) return xErrno_NoMemory;
  s->config = *config;
  memcpy(s->peer_id, "-XX0100-", 8);
  memcpy(s->peer_id + 8, digest, 12);
  s->random = xReadBe64(digest + 12) | 1;
  xListInit(&s->torrents);
  xListInit(&s->links);
  xListInit(&s->jobs);
  xListInit(&s->reads);
  xListInit(&s->datagrams);
  *out = s;
  return xErrno_Ok;
}

uint32_t btRandom(BtSession *s) {
  // Only for scheduling, transaction IDs and jitter. DHT tokens use a MAC.
  uint64_t x = s->random;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  s->random = x;
  return (uint32_t)((x * UINT64_C(2685821657736338717)) >> 32);
}

xErrno btTime(BtSession *s, uint64_t now) {
  if (!s || now < s->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (s->write.id || s->closed) return xErrno_InvalidState;
  s->now = now;
  return s->error;
}

BtTorrent *btFind(BtSession *s, xBtTorrentId id) {
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) if (t->stats.id == id) return t;
  return NULL;
}

static BtTorrent *lookup(BtSession *s, const xBtInfoHash *hash) {
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    if (t->stats.state >= xBtState_Failed) continue;
    if (btHashEqual(hash, &t->v1) || btHashEqual(hash, &t->v2)) return t;
  }
  return NULL;
}

BtTorrent *btRoute(BtSession *s, const uint8_t *hash, bool *v2) {
  BtTorrent *found = NULL;
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    if (!btOnline(t)) continue;
    bool first  = t->v1.kind && !memcmp(t->v1.bytes, hash, 20);
    bool second = t->v2.kind && !memcmp(t->v2.bytes, hash, 20);
    if (!first && !second) continue;
    if (found || (first && second)) return NULL;
    *v2   = second;
    found = t;
  }
  return found;
}

xErrno xBtFindTorrent(xBtSession handle, const xBtInfoHash *hash, xBtTorrentId *out) {
  if (!handle || !out || !hash || (hash->kind != xBtHashKind_V1 && hash->kind != xBtHashKind_V2))
    return xErrno_InvalidArg;
  BtTorrent *t = lookup(handle, hash);
  if (!t) return xErrno_NotFound;
  *out = t->stats.id;
  return xErrno_Ok;
}

xErrno xBtGetHashes(xBtSession handle, xBtTorrentId id, xBtInfoHash *v1, xBtInfoHash *v2) {
  if (!handle || !v1 || !v2) return xErrno_InvalidArg;
  BtTorrent *t = btFind(handle, id);
  if (!t || t->stats.state >= xBtState_Removing) return xErrno_NotFound;
  *v1 = t->v1;
  *v2 = t->v2;
  return xErrno_Ok;
}

xErrno xBtGetMetainfo(xBtSession handle, xBtTorrentId id, xBtMetainfo *out) {
  if (!out || !handle) return xErrno_InvalidArg;
  *out         = NULL;
  BtTorrent *t = btFind(handle, id);
  if (!t || t->stats.state >= xBtState_Removing) return xErrno_NotFound;
  if (!t->meta) return xErrno_Again;
  xBtMetainfoRetain(t->meta);
  *out = t->meta;
  return xErrno_Ok;
}

xErrno xBtGetStats(xBtSession handle, xBtTorrentId id, xBtStats *out) {
  if (!out || !handle) return xErrno_InvalidArg;
  BtTorrent *t = btFind(handle, id);
  if (!t) return xErrno_NotFound;
  *out = t->stats;
  return xErrno_Ok;
}

static void freeTorrent(BtTorrent *t) {
  BtSession *s = t->session;
  btDiscoveryFree(t);
  btResetMetadata(t);
  btFreeProofs(t);
  btRetirePieces(t, false);
  xBtMetainfoRelease(t->meta);
  free(t->selection);
  free(t->selected);
  free(t->available);
  free(t->wanted);
  free(t->rarity);
  xListDel(&t->link);
  --s->torrent_count;
  free(t);
}

static xErrno planFiles(BtTorrent *t, const BtMeta *meta) {
  const xBtInfo *info = &meta->info;
  if (info->piece_length > t->session->config.piece_bytes ||
      info->encoded_size > t->session->config.metadata_bytes)
    return xErrno_Busy;
  uint32_t count    = info->piece_count;
  t->bitfield_bytes = (count + 7) / 8;
  t->selected       = calloc(info->file_count, 1);
  t->available      = calloc(t->bitfield_bytes * 3 + 1, 1);
  t->wanted         = calloc(count + 1, sizeof(*t->wanted));
  t->rarity         = calloc(count + 1, sizeof(*t->rarity));
  if (!t->selected || !t->available || !t->wanted || !t->rarity) return xErrno_NoMemory;
  t->durable    = t->available + t->bitfield_bytes;
  t->candidates = t->durable + t->bitfield_bytes;
  if (t->options.mode == xBtMode_Selected) {
    for (size_t i = 0; i < t->options.file_count; ++i) {
      if (t->selection[i] >= info->file_count) return xErrno_InvalidArg;
      t->selected[t->selection[i]] = 1;
    }
  } else {
    memset(t->selected, 1, info->file_count);
  }
  for (uint32_t i = 0; i < info->file_count; ++i) {
    if (!t->selected[i]) continue;
    const xBtFile *file   = &meta->files[i];
    uint64_t       offset = file->offset;
    uint64_t       end    = offset + file->length;
    t->stats.wanted_bytes += file->length;
    while (offset < end) {
      uint32_t index = (uint32_t)(offset / info->piece_length);
      uint64_t next  = BT_MIN(end, (uint64_t)(index + 1) * info->piece_length);
      t->wanted[index] += (uint32_t)(next - offset);
      offset = next;
    }
  }
  return xErrno_Ok;
}

static bool matches(const BtTorrent *t, const xBtInfo *info) {
  return (!t->v1.kind || btHashEqual(&t->v1, &info->v1)) &&
         (!t->v2.kind || btHashEqual(&t->v2, &info->v2));
}

xErrno btInstallMeta(BtTorrent *t, BtMeta *meta) {
  const xBtInfo *info = &meta->info;
  if (!matches(t, info)) return xErrno_InvalidArg;
  xErrno err = planFiles(t, meta);
  if (err) return err;
  xBtMetainfoRetain(meta);
  t->meta = meta;
  err     = btInitProofs(t);
  if (err) return err;
  // A new alias can belong to a second, still unverified magnet. Resolve
  // ownership before either can issue a second PrepareStore for the content.
  BtTorrent *other;
  xListForEachEntry(other, &t->session->torrents, link) {
    if (other == t || other->stats.state >= xBtState_Failed) continue;
    if (!btHashEqual(&other->v1, &info->v1) && !btHashEqual(&other->v2, &info->v2)) continue;
    if (other->meta) return xErrno_AlreadyExists;
    xBtError error = btError(other, xBtErrorKind_IdentityMismatch, xErrno_InvalidArg);
    if (matches(other, info)) {
      error           = btError(other, xBtErrorKind_DuplicateTorrent, xErrno_AlreadyExists);
      error.duplicate = t->stats.id;
    }
    btStop(other, xBtState_Failed, error);
  }
  t->v1           = info->v1;
  t->v2           = info->v2;
  t->stats.length = info->length;
  btState(t, xBtState_PreparingStore);
  return xErrno_Ok;
}

static xErrno add(BtSession *s, uint64_t now, BtMeta *meta, const BtMagnet *magnet,
                  const xBtAddOptions *options, xBtTorrentId *out) {
  xErrno err = btTime(s, now);
  if (err) return err;
  if (!out || (!meta && !magnet)) return xErrno_InvalidArg;
  if (s->closing) return xErrno_InvalidState;
  xBtAddOptions opt = options ? *options : (xBtAddOptions){0};
  if (opt.mode < xBtMode_All || opt.mode > xBtMode_OnDemand || opt.discovery < xBtDiscovery_Auto ||
      opt.discovery > xBtDiscovery_Public || opt.file_count > XBT_MAX_FILES ||
      (opt.file_count && !opt.files) || (opt.mode == xBtMode_Selected) != (opt.file_count != 0) ||
      opt.peer_count > s->config.max_candidates || (opt.peer_count && !opt.peers) ||
      opt.tracker_count > BT_TRACKERS || (opt.tracker_count && !opt.trackers))
    return xErrno_InvalidArg;
  xBtInfoHash v1 = {0}, v2 = {0};
  if (meta) {
    v1 = meta->info.v1;
    v2 = meta->info.v2;
  } else {
    if (magnet->has_v1) {
      v1.kind = xBtHashKind_V1;
      memcpy(v1.bytes, magnet->v1, 20);
    }
    if (magnet->has_v2) {
      v2.kind = xBtHashKind_V2;
      memcpy(v2.bytes, magnet->v2, 32);
    }
  }
  BtTorrent *known = lookup(s, &v1);
  if (!known) known = lookup(s, &v2);
  if (known) {
    *out = known->stats.id;
    if (((known->meta || known->v1.kind) && v1.kind && !btHashEqual(&known->v1, &v1)) ||
        ((known->meta || known->v2.kind) && v2.kind && !btHashEqual(&known->v2, &v2)))
      return xErrno_InvalidArg;
    return xErrno_AlreadyExists;
  }
  if (s->torrent_count >= s->config.max_torrents) return xErrno_Busy;
  BtTorrent *t = calloc(1, sizeof(*t));
  if (!t) return xErrno_NoMemory;
  t->session    = s;
  t->stats.id   = btId(s);
  t->v1         = v1;
  t->v2         = v2;
  t->options    = opt;
  t->generation = 1;
  xListInit(&t->pieces);
  xListAddTail(&s->torrents, &t->link);
  ++s->torrent_count;
  if (opt.file_count) {
    size_t bytes = sizeof(*t->selection) * opt.file_count;
    t->selection = malloc(bytes);
    if (!t->selection)
      err = xErrno_NoMemory;
    else
      memcpy(t->selection, opt.files, bytes);
  }
  if (!err && meta) err = btInstallMeta(t, meta);
  if (!err) err = btDiscoveryInit(t, magnet);
  if (!err) err = s->error;
  if (err) {
    freeTorrent(t);
    return err;
  }
  t->options.files    = t->selection;
  t->options.peers    = NULL;
  t->options.trackers = NULL;
  btDiscoveryStart(t);
  t->dirty = true;
  *out     = t->stats.id;
  return xErrno_Ok;
}

xErrno xBtAddTorrent(xBtSession session, uint64_t now, xBtMetainfo meta,
                     const xBtAddOptions *options, xBtTorrentId *out) {
  return add(session, now, meta, NULL, options, out);
}

xErrno xBtAddMagnet(xBtSession session, uint64_t now, const char *uri, size_t len,
                    const xBtAddOptions *options, xBtTorrentId *out) {
  BtMagnet magnet;
  xErrno   err = btMagnetParse(uri, len, &magnet);
  if (!err) err = add(session, now, NULL, &magnet, options, out);
  btMagnetFree(&magnet);
  return err;
}

void btStop(BtTorrent *t, xBtState state, xBtError reason) {
  bool pause     = state == xBtState_Pausing;
  t->stats.error = reason;
  btState(t, state);
  btStopReads(t, reason);
  btDisconnectAll(t);
  btDiscoveryStop(t);
  btResetMetadata(t);
  btResetProofs(t);
  btRetirePieces(t, pause);
  if (!pause) {
    ++t->generation;
    btCancelWork(t->session, t->stats.id, 0, 0);
  }
  btProgress(t);
}

void btProgress(BtTorrent *t) {
  if (!xListEmpty(&t->pieces) || t->control_pending) return;
  // Connect and tracker jobs do not borrow the store. Waiting for a slow
  // dial here would delay publication of already verified data.
  if (t->stats.state == xBtState_Active && t->options.mode != xBtMode_OnDemand &&
      t->stats.wanted_available_bytes == t->stats.wanted_bytes)
    btState(t, xBtState_Publishing);
  if (t->jobs) return;
  if (t->stats.state == xBtState_Pausing && !t->checkpoint_needed && !btStopping(t))
    btState(t, xBtState_Paused);
  if (t->stats.state == xBtState_Removing && !t->prepared && !btStopping(t))
    btState(t, xBtState_Removed);
}

static xErrno control(BtSession *s, xBtTorrentId id, xBtState command) {
  if (!s || !id) return xErrno_InvalidArg;
  if (s->write.id || s->closing) return xErrno_InvalidState;
  BtTorrent *t = btFind(s, id);
  if (!t || t->stats.state >= xBtState_Removing) return xErrno_NotFound;
  if (t->stats.state == command) return xErrno_Ok;
  xBtError none = {0};
  if (command == xBtState_Removing) {
    btStop(t, command, btError(t, xBtErrorKind_Removed, xErrno_Cancelled));
  } else if (t->stats.state == xBtState_Failed) {
    return xErrno_InvalidState;
  } else if (command == xBtState_Pausing) {
    if (t->stats.state != xBtState_Paused)
      btStop(t, command, btError(t, xBtErrorKind_Paused, xErrno_Cancelled));
  } else if (t->stats.state == xBtState_Paused || t->stats.state == xBtState_StorageError) {
    if (t->jobs || !xListEmpty(&t->pieces)) return xErrno_Busy;
    t->stats.error = none;
    if (!t->meta)
      btState(t, xBtState_FetchingMetadata);
    else if (!t->prepared)
      btState(t, xBtState_PreparingStore);
    else if (t->checking < t->meta->info.piece_count)
      btState(t, xBtState_Checking);
    else if (t->published)
      btState(t, xBtState_Completed);
    else
      btState(t, xBtState_Active);
    btDiscoveryStart(t);
    btProgress(t);
  } else if (t->stats.state == xBtState_Pausing) {
    return xErrno_Busy;
  }
  return xErrno_Ok;
}

xErrno xBtPause(xBtSession session, xBtTorrentId id) {
  return control(session, id, xBtState_Pausing);
}
xErrno xBtResume(xBtSession session, xBtTorrentId id) {
  return control(session, id, xBtState_Active);
}
xErrno xBtRemove(xBtSession session, xBtTorrentId id) {
  return control(session, id, xBtState_Removing);
}

xErrno xBtClose(xBtSession handle) {
  BtSession *s = handle;
  if (!s) return xErrno_InvalidArg;
  if (s->write.id) return xErrno_InvalidState;
  if (s->closing) return xErrno_Ok;
  s->closing = true;
  BtLink *peer;
  xListForEachEntry(peer, &s->links, link) btDisconnect(peer);
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    if (t->stats.state < xBtState_Removing)
      btStop(t, xBtState_Removing, btError(t, xBtErrorKind_Closed, xErrno_Cancelled));
  }
  return xErrno_Ok;
}

xErrno xBtPollEvent(xBtSession handle, xBtEvent *out) {
  BtSession *s = handle;
  if (!s || !out) return xErrno_InvalidArg;
  if (s->write.id) return xErrno_InvalidState;
  BtWork *work;
  xListForEachEntry(work, &s->jobs, link) {
    if (!work->cancel || work->notified) continue;
    work->notified = true;
    *out           = (xBtEvent){
                .kind = xBtEventKind_CancelJob, .job = work->info.id, .torrent = work->info.torrent};
    return xErrno_Ok;
  }
  BtLink *peer;
  xListForEachEntry(peer, &s->links, link) {
    if (!peer->closing && !peer->resume_input) continue;
    *out =
      (xBtEvent){.kind    = peer->closing ? xBtEventKind_CloseConnection : xBtEventKind_ResumeInput,
                 .conn    = peer->id,
                 .torrent = peer->torrent ? peer->torrent->stats.id : 0};
    peer->resume_input = false;
    if (peer->closing) btFreeLink(peer);
    return xErrno_Ok;
  }
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    btProgress(t);
    if (!t->dirty) continue;
    t->dirty = false;
    *out     = (xBtEvent){.kind = xBtEventKind_State, .torrent = t->stats.id, .stats = t->stats};
    if (t->stats.state == xBtState_Removed) freeTorrent(t);
    return xErrno_Ok;
  }
  if (s->capacity_event) {
    s->capacity_event = false;
    *out              = (xBtEvent){.kind = xBtEventKind_ReadCapacity};
    return xErrno_Ok;
  }
  if (s->closing && !s->closed && !s->torrent_count && !s->job_count && !s->link_count &&
      !s->read_count) {
    s->closed = true;
    *out      = (xBtEvent){.kind = xBtEventKind_Closed};
    return xErrno_Ok;
  }
  return xErrno_Again;
}

void xBtDestroy(xBtSession handle) {
  BtSession *s = handle;
  if (!s) return;
  BtLink *peer, *next;
  xListForEachEntrySafe(peer, next, &s->links, link) {
    btDisconnect(peer);
    btFreeLink(peer);
  }
  BtRead *read, *rnext;
  xListForEachEntrySafe(read, rnext, &s->reads, link) {
    xListDel(&read->link);
    btBufferRelease(read->buffer);
    free(read);
  }
  BtWork *work, *wnext;
  xListForEachEntrySafe(work, wnext, &s->jobs, link) {
    xListDel(&work->link);
    xBtJobRelease(work);
  }
  BtTorrent *t, *tnext;
  xListForEachEntrySafe(t, tnext, &s->torrents, link) {
    BtPiece *piece;
    xListForEachEntry(piece, &t->pieces, link) piece->pending = 0;
    freeTorrent(t);
  }
  btDhtFree(s);
  BtPacket *packet, *pnext;
  xListForEachEntrySafe(packet, pnext, &s->datagrams, link) {
    xListDel(&packet->link);
    free(packet);
  }
  free(s);
}
