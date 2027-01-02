/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

static BtRead *findRead(BtSession *s, xBtReadId id) {
  BtRead *read;
  xListForEachEntry(read, &s->reads, link) if (read->result.id == id) return read;
  return NULL;
}

static void unlinkRead(BtSession *s, BtRead *read) {
  xListDel(&read->link);
  --s->read_count;
  s->read_bytes -= read->range.length;
  s->capacity_event = true;
}

static void discard(BtSession *s, BtRead *read) {
  if (read->pending) btCancelWork(s, 0, 0, read->result.id);
  if (read->upload) {
    BtLink *peer = btLink(s, read->upload);
    if (peer) --peer->upload_count;
  }
  unlinkRead(s, read);
  btBufferRelease(read->buffer);
  free(read);
}

static void finish(BtSession *s, BtRead *read, xBtError error) {
  if (read->ready) return;
  if (read->pending) btCancelWork(s, 0, 0, read->result.id);
  read->ready        = true;
  read->result.error = error;
  if (!error.kind && read->buffer) {
    read->result.data = read->buffer->data;
    read->result.len  = read->range.length;
  }
}

static xErrno newRead(BtTorrent *t, xBtRange range, BtRead **out) {
  BtSession *s = t->session;
  if (s->read_count >= s->config.max_reads || range.length > s->config.read_bytes - s->read_bytes)
    return xErrno_Again;
  BtRead *read = calloc(1, sizeof(*read));
  if (!read) return xErrno_NoMemory;
  if (range.length) {
    read->buffer = btBuffer(range.length);
    if (!read->buffer) {
      free(read);
      return xErrno_NoMemory;
    }
  }
  read->result.id      = btId(s);
  read->result.torrent = t->stats.id;
  read->range          = range;
  xListAddTail(&s->reads, &read->link);
  ++s->read_count;
  s->read_bytes += range.length;
  *out = read;
  return xErrno_Ok;
}

xErrno xBtReadAt(xBtSession handle, xBtTorrentId id, xBtFileId file, uint64_t offset,
                 size_t max_bytes, uint64_t due, xBtReadId *out) {
  BtSession *s = handle;
  if (!s || !id || !out) return xErrno_InvalidArg;
  if (s->write.id || s->closing) return xErrno_InvalidState;
  BtTorrent *t = btFind(s, id);
  if (!t || t->stats.state >= xBtState_Removing) return xErrno_NotFound;
  if (t->stats.state >= xBtState_Pausing || !t->meta) return xErrno_InvalidState;
  if (file >= t->meta->info.file_count || !t->selected[file]) return xErrno_InvalidArg;
  size_t   limit = BT_MIN(s->config.read_bytes, 256u * 1024u);
  xBtRange range;
  xErrno   err = xBtMapFile(t->meta, file, offset, BT_MIN(max_bytes, limit), &range);
  if (err) return err;
  BtRead *read;
  err = newRead(t, range, &read);
  if (err) return err;
  read->file   = file;
  read->offset = offset;
  read->due    = due;
  if (!range.length) finish(s, read, (xBtError){0});
  *out = read->result.id;
  return xErrno_Ok;
}

xErrno xBtCancelRead(xBtSession handle, xBtReadId id) {
  BtSession *s = handle;
  if (!s || !id) return xErrno_InvalidArg;
  if (s->write.id) return xErrno_InvalidState;
  BtRead *read = findRead(s, id);
  if (!read || read->upload || read->ready) return xErrno_NotFound;
  BtTorrent *t = btFind(s, read->result.torrent);
  finish(s, read, btError(t, xBtErrorKind_Cancelled, xErrno_Cancelled));
  btReprioritize(t);
  return xErrno_Ok;
}

xErrno xBtPollRead(xBtSession handle, xBtRead *out) {
  BtSession *s = handle;
  if (!s || !out) return xErrno_InvalidArg;
  if (s->write.id) return xErrno_InvalidState;
  BtRead *read;
  xListForEachEntry(read, &s->reads, link) {
    if (read->upload || !read->ready) continue;
    unlinkRead(s, read);
    *out       = read->result;
    out->owner = read->buffer;
    free(read);
    return xErrno_Ok;
  }
  return xErrno_Again;
}

void xBtReadRelease(xBtRead *read) {
  if (!read) return;
  btBufferRelease(read->owner);
  *read = (xBtRead){0};
}

void btStopReads(BtTorrent *t, xBtError error) {
  BtRead *read, *next;
  xListForEachEntrySafe(read, next, &t->session->reads, link) {
    if (read->result.torrent != t->stats.id) continue;
    if (read->upload)
      discard(t->session, read);
    else
      finish(t->session, read, error);
  }
}

void btWakeReads(BtTorrent *t, const BtPiece *piece) {
  BtRead *read;
  xListForEachEntry(read, &t->session->reads, link) {
    if (read->result.torrent != t->stats.id || read->ready || read->pending || read->upload ||
        read->range.piece != piece->index)
      continue;
    memcpy(read->buffer->data, piece->buffer->data + read->range.begin, read->range.length);
    finish(t->session, read, (xBtError){0});
  }
}

xErrno btUpload(BtLink *peer, xBtRange range) {
  BtTorrent *t = peer->torrent;
  xBtPiece   piece;
  if (!range.length || range.length > XBT_BLOCK_SIZE ||
      xBtMetainfoPiece(t->meta, range.piece, &piece) || range.begin >= piece.wire_length ||
      range.length > piece.wire_length - range.begin)
    return xErrno_InvalidArg;
  if (!peer->unchoked || !btTest(t->available, range.piece) ||
      peer->upload_count >= peer->session->config.request_window)
    return xErrno_Again;
  BtRead *read;
  xErrno  err = newRead(t, range, &read);
  if (err) return err;
  read->upload = peer->id;
  read->file   = piece.first_file;
  ++peer->upload_count;
  return xErrno_Ok;
}

void btCancelUpload(BtLink *peer, const xBtRange *range) {
  BtRead *read, *next;
  xListForEachEntrySafe(read, next, &peer->session->reads, link) {
    if (read->upload != peer->id) continue;
    if (range && (range->piece != read->range.piece || range->begin != read->range.begin ||
                  range->length != read->range.length))
      continue;
    // Once a piece frame is queued the read is already gone. Until then
    // a v2 requester is still owed one terminal response, even on cancel.
    xBtRange pending = read->range;
    discard(peer->session, read);
    if (peer->v2 && !peer->closing && !btSendRange(peer, 16, pending, NULL)) {
      btDisconnect(peer);
      return;
    }
    if (range) break;
  }
}

BtWork *btReadJob(BtTorrent *t) {
  BtSession *s = t->session;
  BtRead    *read, *next;
  xListForEachEntrySafe(read, next, &s->reads, link) {
    if (read->result.torrent != t->stats.id || read->ready || read->pending ||
        !btTest(t->available, read->range.piece))
      continue;
    uint32_t length = read->range.length - read->progress;
    if (read->upload) {
      BtLink  *peer = btLink(s, read->upload);
      uint64_t pos  = (uint64_t)read->range.piece * t->meta->info.piece_length + read->range.begin +
                     read->progress;
      const xBtFile *file = xBtMetainfoFile(t->meta, read->file);
      while (file && file->offset + file->length <= pos)
        file = xBtMetainfoFile(t->meta, ++read->file);
      if (!file || pos < file->offset) {
        // Explicit BEP 47 padding never touches the filesystem.
        memset(read->buffer->data + read->progress, 0, length);
        read->progress += length;
        length = 0;
      }
      if (!length) {
        if (!peer || btSendBlock(peer, read)) discard(s, read);
        continue;
      }
      read->offset = pos - file->offset;
      if (length > file->length - read->offset) length = (uint32_t)(file->length - read->offset);
    }
    BtWork *job = btJob(t, xBtJobKind_StoreRead, read->buffer);
    if (!job) return NULL;
    job->read        = read->result.id;
    job->info.conn   = read->upload;
    job->info.file   = read->file;
    job->info.piece  = read->range.piece;
    job->info.offset = read->offset;
    job->info.dst    = read->buffer->data + read->progress;
    job->info.len    = length;
    read->pending    = true;
    return job;
  }
  return NULL;
}

void btReadDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  BtRead *read = findRead(t->session, job->read);
  if (!read || read->ready) return;
  read->pending = false;
  if (result->status == xErrno_Again) return;
  if (result->status) {
    btInvalidate(t, read->range.piece);
    btStorageError(t, job, result);
    return;
  }
  read->progress += (uint32_t)job->info.len;
  if (!read->upload) finish(t->session, read, (xBtError){0});
}
