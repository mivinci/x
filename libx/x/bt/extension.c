/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "session_private.h"

enum {
  METADATA  = 1,
  PEX       = 2,
  HOLEPUNCH = 3
};

static bool extended(BtLink *peer, uint8_t id, const BtWriter *header, BtSpan suffix) {
  if (header->error) return false;
  BtFrame *frame = btMessage(peer, 20, 1 + header->len + suffix.len);
  if (!frame) return false;
  frame->data[5] = id;
  memcpy(frame->data + 6, header->data, header->len);
  if (suffix.len) memcpy(frame->data + 6 + header->len, suffix.data, suffix.len);
  return true;
}

void btExtendedHandshake(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  BtSession *s = peer->session;
  uint8_t    data[256];
  BtWriter   w = {.data = data, .cap = sizeof(data)};
  btText(&w, "d1:md");
  if (s->config.enable_utp && btPublic(t)) btText(&w, "12:ut_holepunchi3e");
  btText(&w, "11:ut_metadatai1e");
  if (s->config.enable_pex && btPublic(t)) btText(&w, "6:ut_pexi2e");
  btText(&w, "e");
  if (t->meta) {
    btText(&w, "13:metadata_size");
    btInteger(&w, (int64_t)t->meta->info.encoded_size);
  }
  if (s->config.listen_port) {
    btText(&w, "1:p");
    btInteger(&w, s->config.listen_port);
  }
  btText(&w, "4:reqq");
  btInteger(&w, s->config.request_window);
  btText(&w, "e");
  if (!extended(peer, 0, &w, (BtSpan){0})) btDisconnect(peer);
}

static bool number(const BtNode *node, int64_t max) {
  return node && node->kind == BT_INT && node->integer >= 0 && node->integer <= max;
}

static bool mapping(const BtNode *dict, const char *name, uint8_t *out) {
  const BtNode *value = btGet(dict, name);
  if (!value) return true;
  if (!number(value, 255)) return false;
  *out = (uint8_t)value->integer;
  return true;
}

static xErrno negotiate(BtLink *peer, const BtNode *dict) {
  const BtNode *m = btGet(dict, "m");
  if ((m && m->kind != BT_DICT) || !mapping(m, "ut_metadata", &peer->metadata_id) ||
      !mapping(m, "ut_pex", &peer->pex_id) || !mapping(m, "ut_holepunch", &peer->holepunch_id))
    return xErrno_InvalidArg;
  const BtNode *size = btGet(dict, "metadata_size");
  if (size && !peer->torrent->meta) {
    if (!number(size, (int64_t)peer->session->config.metadata_bytes) || !size->integer ||
        (peer->metadata_size && size->integer != peer->metadata_size))
      return xErrno_InvalidArg;
    peer->metadata_size = (uint32_t)size->integer;
  }
  const BtNode *port = btGet(dict, "p");
  if (number(port, UINT16_MAX)) peer->listen_port = (uint16_t)port->integer;
  const BtNode *reqq = btGet(dict, "reqq");
  if (number(reqq, UINT32_MAX) && reqq->integer)
    peer->request_limit = BT_MIN((uint32_t)reqq->integer, peer->window);
  if (!peer->metadata_id && peer->id == peer->torrent->metadata_peer && !peer->torrent->verifying)
    btResetMetadata(peer->torrent);
  return xErrno_Ok;
}

static bool metadataMessage(BtLink *peer, unsigned type, uint32_t index) {
  const BtMeta *meta = peer->torrent->meta;
  uint8_t       header[128];
  BtWriter      w = {.data = header, .cap = sizeof(header)};
  btText(&w, "d8:msg_type");
  btInteger(&w, type);
  btText(&w, "5:piece");
  btInteger(&w, index);
  BtSpan block = {0};
  if (type == 1) {
    size_t start = (size_t)index * XBT_BLOCK_SIZE;
    btText(&w, "10:total_size");
    btInteger(&w, (int64_t)meta->info.encoded_size);
    block.data = meta->info.encoded + start;
    block.len  = BT_MIN(meta->info.encoded_size - start, XBT_BLOCK_SIZE);
  }
  btText(&w, "e");
  return extended(peer, peer->metadata_id, &w, block);
}

void btResetMetadata(BtTorrent *t) {
  BtLink *peer = btLink(t->session, t->metadata_peer);
  if (peer) peer->metadata_expiry = 0;
  if (t->metadata) t->session->metadata_bytes -= t->metadata->size;
  btBufferRelease(t->metadata);
  t->metadata          = NULL;
  t->metadata_peer     = 0;
  t->metadata_received = 0;
  t->verifying         = false;
}

static void fetchMetadata(BtLink *peer) {
  BtTorrent *t = peer->torrent;
  BtSession *s = peer->session;
  if (!peer->metadata_id || !peer->metadata_size || peer->metadata_expiry ||
      t->stats.state != xBtState_FetchingMetadata || t->verifying ||
      (t->metadata_peer && t->metadata_peer != peer->id))
    return;
  if (!t->metadata) {
    if (peer->metadata_size > s->config.metadata_bytes - s->metadata_bytes) return;
    t->metadata = btBuffer(peer->metadata_size);
    if (!t->metadata) {
      s->error = xErrno_NoMemory;
      return;
    }
    t->metadata_peer = peer->id;
    s->metadata_bytes += t->metadata->size;
  }
  if (t->metadata_received == t->metadata->size) return;
  peer->metadata_block = (uint32_t)(t->metadata_received / XBT_BLOCK_SIZE);
  if (metadataMessage(peer, 0, peer->metadata_block))
    peer->metadata_expiry = btAfter(s->now, s->config.request_timeout_ns);
}

static xErrno metadata(BtLink *peer, const BtNode *dict, BtSpan payload) {
  const BtNode *type  = btGet(dict, "msg_type");
  const BtNode *piece = btGet(dict, "piece");
  if (!number(type, INT32_MAX) || !number(piece, INT32_MAX)) return xErrno_InvalidArg;
  uint32_t   index = (uint32_t)piece->integer;
  BtTorrent *t     = peer->torrent;
  if (type->integer == 0) {
    if (payload.len || !peer->metadata_id) return xErrno_InvalidArg;
    bool allowed = t->meta && (t->options.upload || t->options.seed) &&
                   index < btCeilDiv(t->meta->info.encoded_size, XBT_BLOCK_SIZE);
    return metadataMessage(peer, allowed ? 1 : 2, index) ? xErrno_Ok : xErrno_Busy;
  }
  if (type->integer > 2) return xErrno_Ok;
  if (t->metadata_peer != peer->id || !peer->metadata_expiry || index != peer->metadata_block)
    return xErrno_InvalidArg;
  if (type->integer == 2) return xErrno_NotFound;
  const BtNode *total = btGet(dict, "total_size");
  if (!number(total, XBT_MAX_METADATA) || total->integer != peer->metadata_size ||
      payload.len != BT_MIN(XBT_BLOCK_SIZE, t->metadata->size - t->metadata_received))
    return xErrno_InvalidArg;
  memcpy(t->metadata->data + t->metadata_received, payload.data, payload.len);
  t->metadata_received += payload.len;
  peer->metadata_expiry = 0;
  return xErrno_Ok;
}

BtWork *btMetadataJob(BtTorrent *t, uint32_t ready) {
  if (!(ready & XBT_JOB(xBtJobKind_VerifyMetadata)) || !t->metadata || t->verifying ||
      t->metadata_received != t->metadata->size)
    return NULL;
  BtWork *job = btJob(t, xBtJobKind_VerifyMetadata, t->metadata);
  if (!job) return NULL;
  job->info.src = t->metadata->data;
  job->info.len = t->metadata->size;
  job->token    = t->metadata_peer;
  t->verifying  = true;
  return job;
}

void btMetadataDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  if (job->buffer != t->metadata || job->generation != t->generation) return;
  if (result->status == xErrno_Again) {
    t->verifying = false;
    return;
  }
  BtMeta *meta = job->parsed;
  btResetMetadata(t);
  if (result->status || !meta || (t->v1.kind && !btHashEqual(&t->v1, &meta->info.v1)) ||
      (t->v2.kind && !btHashEqual(&t->v2, &meta->info.v2))) {
    BtLink *bad = btLink(t->session, job->token);
    if (bad) btDisconnect(bad);
    return;
  }
  xErrno err = btInstallMeta(t, meta);
  if (err) {
    xBtErrorKind kind =
      err == xErrno_InvalidArg ? xBtErrorKind_InvalidSelection : xBtErrorKind_Limit;
    btStop(t, xBtState_Failed, btError(t, kind, err));
    return;
  }
  if (btPrivate(t)) btDiscoveryPrivate(t);
  if (!btOnline(t)) return;
  btDiscoveryStart(t);
  BtLink *peer;
  xListForEachEntry(peer, &t->session->links, link) {
    if (peer->torrent != t || peer->closing || !peer->handshake) continue;
    btLinkMetadata(peer);
    if (peer->extension && !peer->closing) btExtendedHandshake(peer);
  }
}

static bool inList(const xBtAddress *addresses, size_t count, const xBtAddress *address) {
  for (size_t i = 0; i < count; ++i)
    if (btSameAddress(addresses + i, address)) return true;
  return false;
}

// A TCP accept sees the remote ephemeral port. Only the listen port from
// the extended handshake is useful for PEX and assisted uTP connections.
static xBtAddress contact(const BtLink *peer) {
  xBtAddress address = peer->peer.address;
  if (!peer->outgoing && peer->peer.transport == xBtTransport_Tcp) address.port = peer->listen_port;
  return address;
}

static void pexDelta(BtWriter *w, uint8_t family, const xBtAddress *addresses, size_t count,
                     const xBtAddress *known, size_t known_count, const uint8_t *flags) {
  uint8_t compact[50 * 18];
  uint8_t attributes[50];
  size_t  n = 0, entries = 0;
  for (size_t i = 0; i < count; ++i) {
    const xBtAddress *address = addresses + i;
    if (address->family != family || inList(known, known_count, address)) continue;
    n += btPack(compact + n, address);
    if (flags) attributes[entries++] = flags[i];
  }
  if (!n) return;
  if (flags)
    btText(w, family == 4 ? "5:added" : "6:added6");
  else
    btText(w, family == 4 ? "7:dropped" : "8:dropped6");
  btString(w, (BtSpan){compact, n});
  if (flags) {
    btText(w, family == 4 ? "7:added.f" : "8:added6.f");
    btString(w, (BtSpan){attributes, entries});
  }
}

static void sendPex(BtLink *peer) {
  BtSession *s = peer->session;
  if (peer->pex_due > s->now) return;
  peer->pex_due = btAfter(s->now, 60 * BT_SECOND);
  xBtAddress addrs[50];
  uint8_t    flags[50] = {0};
  size_t     count     = 0;
  BtLink    *other;
  xListForEachEntry(other, &s->links, link) {
    if (other == peer || other->torrent != peer->torrent || !other->handshake || other->closing ||
        other->peer.transport == xBtTransport_WebRtc)
      continue;
    xBtAddress address = contact(other);
    if (!btAddressValid(&address) || inList(addrs, count, &address)) continue;
    if (other->peer.transport == xBtTransport_Utp || other->holepunch_id) flags[count] |= 4;
    if (other->holepunch_id) flags[count] |= 8;
    if (other->outgoing) flags[count] |= 16;
    addrs[count++] = address;
    if (count == 50) break;
  }
  uint8_t  data[2048];
  BtWriter w = {.data = data, .cap = sizeof(data)};
  btText(&w, "d");
  pexDelta(&w, 4, addrs, count, peer->advertised, peer->advertised_count, flags);
  pexDelta(&w, 6, addrs, count, peer->advertised, peer->advertised_count, flags);
  pexDelta(&w, 4, peer->advertised, peer->advertised_count, addrs, count, NULL);
  pexDelta(&w, 6, peer->advertised, peer->advertised_count, addrs, count, NULL);
  if (w.len == 1) return;
  btText(&w, "e");
  if (!extended(peer, peer->pex_id, &w, (BtSpan){0})) return;
  if (!peer->advertised) peer->advertised = malloc(sizeof(addrs));
  if (peer->advertised) {
    memcpy(peer->advertised, addrs, count * sizeof(*addrs));
    peer->advertised_count = count;
  }
}

static xErrno pexList(BtLink *peer, const BtNode *dict, const char *name, size_t stride,
                      const char *flag_name) {
  const BtNode *list = btGet(dict, name);
  if (!list) return xErrno_Ok;
  const BtNode *flags = flag_name ? btGet(dict, flag_name) : NULL;
  if (list->kind != BT_STR || list->str.len % stride || list->str.len / stride > 200 ||
      (flags && (flags->kind != BT_STR || flags->str.len != list->str.len / stride)))
    return xErrno_InvalidArg;
  for (size_t pos = 0; pos < list->str.len; pos += stride) {
    xBtPeer candidate = {0};
    if (!btCompact((BtSpan){list->str.data + pos, stride}, &candidate.address)) continue;
    if (flag_name) {
      if (flags && (flags->str.data[pos / stride] & 4) && peer->session->config.enable_utp)
        candidate.transport = xBtTransport_Utp;
      candidate.identity = peer->v2 ? xBtHashKind_V2 : xBtHashKind_V1;
      btCandidate(peer->torrent, &candidate, BT_PEX, peer->id);
    } else {
      btForgetPeer(peer, &candidate.address);
    }
  }
  return xErrno_Ok;
}

static xErrno receivePex(BtLink *peer, const BtNode *dict) {
  if (!btPublic(peer->torrent) || !peer->session->config.enable_pex) return xErrno_Ok;
  if (peer->pex_received > peer->session->now) return xErrno_Ok;
  peer->pex_received = btAfter(peer->session->now, 60 * BT_SECOND);
  xErrno err         = pexList(peer, dict, "added", 6, "added.f");
  if (!err) err = pexList(peer, dict, "added6", 18, "added6.f");
  if (!err) err = pexList(peer, dict, "dropped", 6, NULL);
  if (!err) err = pexList(peer, dict, "dropped6", 18, NULL);
  return err;
}

static void holeMessage(BtLink *peer, uint8_t type, const xBtAddress *address, uint32_t error) {
  if (!peer->holepunch_id || !btAddressValid(address)) return;
  uint8_t data[24] = {type, (uint8_t)(address->family == 6)};
  size_t  n        = btPack(data + 2, address);
  xWriteBe32(data + 2 + n, error);
  BtWriter w = {.data = data, .cap = sizeof(data), .len = n + 6};
  extended(peer, peer->holepunch_id, &w, (BtSpan){0});
}

void btRendezvous(BtLink *via, const xBtAddress *address) {
  if (btPublic(via->torrent) && via->session->config.enable_utp) holeMessage(via, 0, address, 0);
}

static xErrno holepunch(BtLink *peer, BtSpan body) {
  if (!peer->session->config.enable_utp || !btPublic(peer->torrent) || !peer->holepunch_id)
    return xErrno_Ok;
  if (body.len < 2 || body.data[1] > 1) return xErrno_InvalidArg;
  size_t  stride = body.data[1] ? 18 : 6;
  uint8_t type   = body.data[0];
  if (type > 2 || (body.len != stride + 6 && (type == 2 || body.len != stride + 2)))
    return xErrno_InvalidArg;
  if (type == 2) return xErrno_Ok;
  xBtPeer target = {.transport = xBtTransport_Utp};
  if (!btCompact((BtSpan){body.data + 2, stride}, &target.address)) return xErrno_InvalidArg;
  BtLink *other;
  xListForEachEntry(other, &peer->session->links, link) {
    if (other->torrent != peer->torrent || other->closing || !other->handshake) continue;
    xBtAddress address = contact(other);
    if (!btSameAddress(&address, &target.address)) continue;
    if (type == 1) return xErrno_Ok;
    if (other == peer || !other->holepunch_id) {
      holeMessage(peer, 2, &target.address, other == peer ? 4 : 3);
    } else {
      xBtAddress source = contact(peer);
      if (!btAddressValid(&source)) {
        holeMessage(peer, 2, &target.address, 2);
        return xErrno_Ok;
      }
      holeMessage(peer, 1, &target.address, 0);
      holeMessage(other, 1, &source, 0);
    }
    return xErrno_Ok;
  }
  if (type == 0)
    holeMessage(peer, 2, &target.address, 2);
  else
    btCandidate(peer->torrent, &target, BT_RENDEZVOUS, peer->id);
  return xErrno_Ok;
}

xErrno btExtension(BtLink *peer, BtSpan message) {
  uint8_t id   = message.data[0];
  BtSpan  data = {message.data + 1, message.len - 1};
  if (id == HOLEPUNCH) return holepunch(peer, data);
  if (id > PEX) return xErrno_Ok;
  BtDoc  doc;
  xErrno err = btDecode(data, 2048, 0, &doc);
  if (err) return err;
  size_t header = doc.root->raw.len;
  if (doc.root->kind != BT_DICT || (id != METADATA && header != data.len)) {
    err = xErrno_InvalidArg;
  } else if (id == 0) {
    err = negotiate(peer, doc.root);
  } else if (id == METADATA) {
    if (header > BT_METADATA_HEADER)
      err = xErrno_InvalidArg;
    else
      err = metadata(peer, doc.root, (BtSpan){data.data + header, data.len - header});
  } else {
    err = receivePex(peer, doc.root);
  }
  btDocFree(&doc);
  return err;
}

void btDriveExtension(BtLink *peer) {
  if (!peer->extension) return;
  if (!peer->torrent->meta) fetchMetadata(peer);
  if (peer->pex_id && btPublic(peer->torrent) && peer->session->config.enable_pex)
    sendPex(peer);
  else
    peer->pex_due = 0;
}
