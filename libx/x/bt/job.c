/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

#include <x/base/atomic.h>

BtBuffer *btBuffer(size_t size) {
  if (size > SIZE_MAX - sizeof(BtBuffer)) return NULL;
  BtBuffer *buffer = malloc(sizeof(*buffer) + size);
  if (!buffer) return NULL;
  buffer->refs = 1;
  buffer->size = size;
  return buffer;
}

void btBufferRetain(BtBuffer *buffer) {
  if (buffer) xAtomicAdd(&buffer->refs, 1, xAtomicRelaxed);
}

void btBufferRelease(BtBuffer *buffer) {
  if (buffer && !xAtomicSub(&buffer->refs, 1, xAtomicAcqRel)) free(buffer);
}

BtWork *btJob(BtTorrent *t, xBtJobKind kind, BtBuffer *buffer) {
  BtSession *s   = t->session;
  BtWork    *job = calloc(1, sizeof(*job));
  if (!job) {
    s->error = xErrno_NoMemory;
    return NULL;
  }
  job->refs          = 2; // One for the session and one for the receiving host.
  job->info.id       = btId(s);
  job->info.kind     = kind;
  job->info.torrent  = t->stats.id;
  job->info.metainfo = t->meta;
  job->generation    = t->generation;
  job->buffer        = buffer;
  btBufferRetain(buffer);
  xBtMetainfoRetain(t->meta);
  xListAddTail(&s->jobs, &job->link);
  ++s->job_count;
  ++t->jobs;
  if (kind <= xBtJobKind_WebSocketAnnounce) ++t->network_jobs;
  return job;
}

void btCancelWork(BtSession *s, xBtTorrentId torrent, xBtConnId conn, xBtReadId read) {
  BtWork *job;
  xListForEachEntry(job, &s->jobs, link) {
    if (torrent && job->info.torrent != torrent) continue;
    if (conn && job->info.conn != conn) continue;
    if (read && job->read != read) continue;
    if (job->info.announce.event == xBtAnnounceEvent_Completed ||
        job->info.announce.event == xBtAnnounceEvent_Stopped)
      continue;
    if (job->info.kind != xBtJobKind_CloseStore) job->cancel = true;
  }
}

xBtJobId xBtJobGetId(xBtJob handle) {
  const BtWork *job = handle;
  return job ? job->info.id : 0;
}

const xBtJobInfo *xBtJobGetInfo(xBtJob handle) {
  const BtWork *job = handle;
  return job ? &job->info : NULL;
}

void xBtJobRelease(xBtJob handle) {
  BtWork *job = handle;
  if (!job || xAtomicSub(&job->refs, 1, xAtomicAcqRel)) return;
  xBtMetainfoRelease(job->parsed);
  xBtMetainfoRelease(job->info.metainfo);
  btBufferRelease(job->buffer);
  btBufferRelease(job->extra);
  free(job);
}

xErrno xBtJobExecute(xBtJob handle) {
  BtWork *job = handle;
  if (!job) return xErrno_InvalidArg;
  if (job->executed) return xErrno_InvalidState;
  const xBtJobInfo *info = &job->info;
  switch (info->kind) {
  case xBtJobKind_HashPiece:
    job->execution = xBtHashPiece(info->metainfo, info->piece, info->src, info->len, &job->digests);
    break;
  case xBtJobKind_VerifyMetadata:
    job->execution = btParseInfo(info->src, info->len, &job->parsed);
    break;
  case xBtJobKind_VerifyHashes:
    job->execution = btVerifyHashes(job);
    break;
  default:
    return xErrno_InvalidArg;
  }
  job->executed = true;
  return job->execution;
}

xErrno xBtPollJob(xBtSession handle, uint64_t now, uint32_t ready, xBtJob *out) {
  BtSession *s = handle;
  if (!out) return xErrno_InvalidArg;
  *out       = NULL;
  xErrno err = btTime(s, now);
  if (err) return err;
  if (!ready || s->job_count >= s->config.max_jobs) return xErrno_Again;
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    btProgress(t);
    // Leave room for another torrent even when this one has many slices.
    if (s->torrent_count > 1 && t->jobs >= btCeilDiv(s->config.max_jobs, 2)) continue;
    uint32_t available = ready & ~t->deferred_jobs;
    if (!available) continue;
    BtWork *job = btStoreJob(t, available);
    if (!job && btOnline(t)) job = btMetadataJob(t, available);
    if (!job && btOnline(t)) job = btHashJob(t, available);
    if (!job) job = btNetworkJob(t, available);
    if (!job) continue;
    xListDel(&t->link);
    xListAddTail(&s->torrents, &t->link);
    *out = job;
    return xErrno_Ok;
  }
  return s->error ? s->error : xErrno_Again;
}

static xErrno finishJob(BtSession *s, uint64_t now, xBtJobId id, const xBtJobResult *result,
                        uint64_t retry) {
  if (!result || !id || (result->len && !result->data) ||
      (result->address_count && !result->addresses))
    return xErrno_InvalidArg;
  xErrno err = btTime(s, now);
  if (err) return err;
  BtWork *job;
  xListForEachEntry(job, &s->jobs, link) {
    if (job->info.id != id) continue;
    xBtJobKind kind = job->info.kind;
    if (retry && job->executed) return xErrno_InvalidState;
    if ((kind == xBtJobKind_HashPiece || kind == xBtJobKind_VerifyMetadata ||
         kind == xBtJobKind_VerifyHashes) &&
        !result->status && (!job->executed || job->execution))
      return xErrno_InvalidState;
    BtTorrent *t = btFind(s, job->info.torrent);
    if (retry && !job->cancel && job->generation == t->generation) {
      // Concurrent rejections can only extend an existing hold.
      t->retry_at[kind] = BT_MAX(t->retry_at[kind], retry);
      t->deferred_jobs |= XBT_JOB(kind);
    }
    xListDel(&job->link);
    --s->job_count;
    --t->jobs;
    switch (kind) {
    case xBtJobKind_Resolve:
    case xBtJobKind_Connect:
    case xBtJobKind_HttpAnnounce:
    case xBtJobKind_WebSocketAnnounce:
      --t->network_jobs;
      btNetworkDone(t, job, result);
      break;
    case xBtJobKind_VerifyMetadata:
      btMetadataDone(t, job, result);
      break;
    case xBtJobKind_VerifyHashes:
      btHashesDone(t, job, result);
      break;
    default:
      if (job->leaf_read)
        btHashesDone(t, job, result);
      else
        btStoreDone(t, job, result);
      break;
    }
    xBtJobRelease(job);
    btProgress(t);
    return xErrno_Ok;
  }
  return xErrno_NotFound;
}

xErrno xBtHandleJobResult(xBtSession handle, uint64_t now, xBtJobId id,
                          const xBtJobResult *result) {
  return finishJob(handle, now, id, result, 0);
}

xErrno xBtDeferJob(xBtSession handle, uint64_t now, xBtJobId id, uint64_t retry) {
  if (retry <= now || retry == UINT64_MAX) return xErrno_InvalidArg;
  const xBtJobResult rejected = {.status = xErrno_Again};
  return finishJob(handle, now, id, &rejected, retry);
}
