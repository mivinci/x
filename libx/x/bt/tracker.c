/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "discovery_private.h"

#include <stdio.h>

static bool choose(BtTorrent *t) {
  BtDiscovery *d   = t->discovery;
  uint64_t     now = t->session->now;
  if (!d->tracker_count || d->pending || d->response_due || d->retry > now) return false;
  if (!d->stopping && t->stats.state != xBtState_Active && t->stats.state != xBtState_Completed &&
      t->stats.state != xBtState_FetchingMetadata)
    return false;
  if (d->stopping) {
    size_t index = 0;
    while (index < d->tracker_count && !d->trackers[index].started[0] &&
           !d->trackers[index].started[1])
      ++index;
    if (index == d->tracker_count) return false;
    d->current = index;
  }
  BtTracker *tracker = &d->trackers[d->current];
  for (unsigned i = 0; i < 2; ++i) {
    const xBtInfoHash *hash = i ? &t->v2 : &t->v1;
    if (!hash->kind) continue;
    // A v2-only magnet can learn a v1 alias after starting a WebSocket
    // announce. Finish the same identity on that tracker connection.
    if (tracker->scheme == BT_WEBSOCKET && t->v1.kind && i != (tracker->started[1] ? 1u : 0u))
      continue;
    xBtAnnounceEvent event = xBtAnnounceEvent_None;
    if (!tracker->started[i]) {
      if (d->stopping) continue;
      event = xBtAnnounceEvent_Started;
    } else if (!tracker->completed[i] && t->meta && t->stats.length == t->stats.available_bytes &&
               t->stats.wire_received) {
      event = xBtAnnounceEvent_Completed;
    } else if (d->stopping) {
      event = xBtAnnounceEvent_Stopped;
    } else if (tracker->due[i] > now)
      continue;
    d->identity = i;
    d->announce = (xBtAnnounce){
      .identity   = hash->kind,
      .event      = event,
      .port       = t->session->config.listen_port,
      .left       = t->meta ? t->stats.length - t->stats.available_bytes : XBT_BLOCK_SIZE,
      .uploaded   = t->stats.wire_uploaded,
      .downloaded = t->stats.wire_received,
    };
    memcpy(d->announce.info_hash, hash->bytes, 20);
    memcpy(d->announce.peer_id, t->session->peer_id, 20);
    return true;
  }
  return false;
}

static void escape(char *out, const uint8_t *bytes) {
  static const char hex[] = "0123456789ABCDEF";
  for (unsigned i = 0; i < 20; ++i) {
    *out++ = '%';
    *out++ = hex[bytes[i] >> 4];
    *out++ = hex[bytes[i] & 15];
  }
  *out = 0;
}

static BtBuffer *announceUrl(const BtDiscovery *d, const BtTracker *tracker) {
  const xBtAnnounce *info = &d->announce;
  const char        *url  = tracker->url;
  size_t             len  = strlen(url);
  if (tracker->scheme == BT_WEBSOCKET) {
    BtBuffer *result = btBuffer(len + 1);
    if (result) memcpy(result->data, url, len + 1);
    return result;
  }
  static const char *events[] = {"", "&event=completed", "&event=started", "&event=stopped"};
  char               hash[61], peer[61];
  escape(hash, info->info_hash);
  escape(peer, info->peer_id);
  BtBuffer *result = btBuffer(len + 512);
  if (!result) return NULL;
  int n = snprintf((char *)result->data, result->size,
                   "%s%cinfo_hash=%s&peer_id=%s&port=%u&uploaded=%llu&downloaded=%llu&left=%llu"
                   "&compact=1&key=%08x&numwant=%d%s",
                   url, strchr(url, '?') ? '&' : '?', hash, peer, (unsigned)info->port,
                   (unsigned long long)info->uploaded, (unsigned long long)info->downloaded,
                   (unsigned long long)info->left, (unsigned)d->key,
                   info->event == xBtAnnounceEvent_Stopped ? 0 : 50, events[info->event]);
  if (n < 0 || (size_t)n >= result->size) {
    btBufferRelease(result);
    return NULL;
  }
  return result;
}

static void failed(BtTorrent *t) {
  BtDiscovery *d       = t->discovery;
  BtTracker   *tracker = &d->trackers[d->current];
  d->response_due      = 0;
  d->attempt           = 0;
  tracker->expires     = 0;
  if (d->stopping) {
    tracker->started[d->identity] = false;
    return;
  }
  if (btPrivate(t)) {
    btDisconnectAll(t);
    d->count            = 0;
    tracker->started[0] = tracker->started[1] = false;
  }
  d->current = (d->current + 1) % d->tracker_count;
  if (d->current == 0) {
    d->failures = BT_MIN(d->failures + 1, 7u);
    d->retry    = btAfter(t->session->now, (5 * BT_SECOND) << d->failures);
  }
}

static void success(BtTorrent *t, uint32_t interval) {
  BtDiscovery *d       = t->discovery;
  BtTracker   *tracker = &d->trackers[d->current];
  d->response_due = d->retry = 0;
  d->attempt = d->failures = 0;
  unsigned i               = d->identity;
  tracker->started[i]      = d->announce.event != xBtAnnounceEvent_Stopped;
  if (d->announce.event == xBtAnnounceEvent_Completed || !d->announce.left)
    tracker->completed[i] = true;
  tracker->due[i] = btAfter(t->session->now, BT_MAX(1u, interval) * BT_SECOND);
  if (d->stopping) return;
  size_t first = d->current;
  while (first && d->trackers[first - 1].tier == tracker->tier)
    --first;
  if (first != d->current) {
    BtTracker old      = d->trackers[first];
    d->trackers[first] = *tracker;
    *tracker           = old;
    d->current         = first;
  }
}

BtWork *btTrackerJob(BtTorrent *t, uint32_t ready) {
  if (!choose(t)) return NULL;
  BtDiscovery *d       = t->discovery;
  BtTracker   *tracker = &d->trackers[d->current];
  BtWork      *job;
  if (tracker->scheme == BT_UDP) {
    if (tracker->address.family || !(ready & XBT_JOB(xBtJobKind_Resolve))) return NULL;
    char     host[256];
    uint16_t port;
    if (!btSplitHost(tracker->url + 6, host, &port)) {
      failed(t);
      return NULL;
    }
    job = btResolve(t, host, port);
  } else {
    xBtJobKind kind =
      tracker->scheme == BT_HTTP ? xBtJobKind_HttpAnnounce : xBtJobKind_WebSocketAnnounce;
    if (!(ready & XBT_JOB(kind))) return NULL;
    BtBuffer *url = announceUrl(d, tracker);
    if (!url) {
      t->session->error = xErrno_NoMemory;
      return NULL;
    }
    job = btJob(t, kind, url);
    btBufferRelease(url);
    if (job) {
      job->info.name        = (const char *)job->buffer->data;
      job->info.announce    = d->announce;
      job->info.deadline_ns = btAfter(t->session->now, (d->stopping ? 2 : 20) * BT_SECOND);
    }
  }
  if (job) d->pending = job->info.id;
  return job;
}

static void candidate(BtTorrent *t, xBtAddress address) {
  xBtPeer peer = {.address  = address,
                  .identity = t->discovery->identity ? xBtHashKind_V2 : xBtHashKind_V1};
  btCandidate(t, &peer, BT_TRACKER, 0);
}

static bool compactPeers(BtTorrent *t, BtSpan list, size_t stride) {
  if (list.len % stride) return false;
  size_t count = BT_MIN(list.len / stride, t->session->config.max_candidates);
  for (size_t i = 0; i < count; ++i) {
    xBtAddress address;
    if (btCompact((BtSpan){list.data + i * stride, stride}, &address)) candidate(t, address);
  }
  return true;
}

static bool httpPeers(BtTorrent *t, const BtNode *list, size_t stride) {
  if (!list) return true;
  if (list->kind == BT_STR) return compactPeers(t, list->str, stride);
  if (list->kind != BT_LIST) return false;
  const BtNode *peer = list + 1;
  for (size_t i = 0; i < list->count && i < t->session->config.max_candidates;
       ++i, peer = btNext(peer)) {
    const BtNode *ip   = btGet(peer, "ip");
    const BtNode *port = btGet(peer, "port");
    if (!ip || ip->kind != BT_STR || !ip->str.len || ip->str.len > 255 ||
        memchr(ip->str.data, 0, ip->str.len) || !port || port->kind != BT_INT ||
        port->integer < 1 || port->integer > 65535)
      continue;
    char text[256];
    memcpy(text, ip->str.data, ip->str.len);
    text[ip->str.len] = 0;
    xBtAddress address;
    if (btNumeric(text, (uint16_t)port->integer, &address)) candidate(t, address);
  }
  return true;
}

static uint32_t httpResponse(BtTorrent *t, BtSpan input) {
  BtDoc doc;
  if (input.len > BT_DISCOVERY_REPLY || btDecode(input, 32768, 0, &doc)) return 0;
  const BtNode *interval = btGet(doc.root, "interval");
  const BtNode *minimum  = btGet(doc.root, "min interval");
  const BtNode *v4       = btGet(doc.root, "peers");
  const BtNode *v6       = btGet(doc.root, "peers6");
  uint32_t      time     = 0;
  if (!btGet(doc.root, "failure reason") && doc.root->raw.len == input.len && interval &&
      interval->kind == BT_INT && interval->integer > 0 && interval->integer <= UINT32_MAX &&
      (v4 || v6) && httpPeers(t, v4, 6) && httpPeers(t, v6, 18)) {
    time = (uint32_t)interval->integer;
    if (minimum && minimum->kind == BT_INT && minimum->integer > time &&
        minimum->integer <= UINT32_MAX)
      time = (uint32_t)minimum->integer;
  }
  btDocFree(&doc);
  return time;
}

void btTrackerDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  BtDiscovery *d = t->discovery;
  if (d->pending != job->info.id) return;
  d->pending = 0;
  if (result->status == xErrno_Again || job->cancel ||
      (job->generation != t->generation && !d->stopping))
    return;
  if (result->status) {
    failed(t);
    return;
  }
  if (job->info.kind == xBtJobKind_Resolve) {
    BtTracker *tracker = &d->trackers[d->current];
    for (size_t i = 0; i < result->address_count; ++i) {
      xBtAddress address = result->addresses[i];
      address.port       = job->info.port;
      if (!btAddressValid(&address)) continue;
      tracker->address = address;
      return;
    }
    failed(t);
    return;
  }
  uint32_t interval = result->interval;
  if (d->stopping)
    interval = 1;
  else if (job->info.kind == xBtJobKind_HttpAnnounce)
    interval = httpResponse(t, (BtSpan){result->data, result->len});
  if (interval)
    success(t, interval);
  else
    failed(t);
}

void btDiscoveryWrite(BtTorrent *t) {
  BtDiscovery *d = t->discovery;
  if (!choose(t)) return;
  BtTracker *tracker = &d->trackers[d->current];
  if (tracker->scheme != BT_UDP || !tracker->address.family) return;
  uint8_t data[98] = {0};
  bool    connect  = tracker->expires <= t->session->now;
  if (!d->attempt || connect != d->udp_connect) d->transaction = btRandom(t->session);
  d->udp_connect = connect;
  xWriteBe64(data, connect ? UINT64_C(0x41727101980) : tracker->connection);
  xWriteBe32(data + 8, connect ? 0 : 1);
  xWriteBe32(data + 12, d->transaction);
  if (!connect) {
    memcpy(data + 16, d->announce.info_hash, 20);
    memcpy(data + 36, d->announce.peer_id, 20);
    xWriteBe64(data + 56, d->announce.downloaded);
    xWriteBe64(data + 64, d->announce.left);
    xWriteBe64(data + 72, d->announce.uploaded);
    xWriteBe32(data + 80, (uint32_t)d->announce.event);
    xWriteBe32(data + 88, d->key);
    xWriteBe32(data + 92, d->stopping ? 0 : 50);
    xWriteBe16(data + 96, d->announce.port);
  }
  if (btDatagram(t->session, xBtEndpoint_Tracker, &tracker->address, t->stats.id,
                 (BtSpan){data, connect ? 16 : sizeof(data)}))
    return;
  d->waiting_to_send = true;
  d->response_due =
    btAfter(t->session->now, d->stopping ? 2 * BT_SECOND : t->session->config.request_timeout_ns);
}

void btTrackerSent(BtTorrent *t, xErrno status) {
  BtDiscovery *d     = t->discovery;
  d->waiting_to_send = false;
  if (status) {
    failed(t);
    return;
  }
  // Retransmission time runs from acceptance, excluding UDP backpressure.
  uint64_t delay  = d->stopping ? 2 * BT_SECOND : (15 * BT_SECOND) << d->attempt;
  d->response_due = btAfter(t->session->now, delay);
}

xErrno btTrackerInput(BtSession *s, const xBtAddress *from, BtSpan data) {
  if (data.len < 8) return xErrno_InvalidArg;
  BtTorrent *t;
  xListForEachEntry(t, &s->torrents, link) {
    BtDiscovery *d = t->discovery;
    if (!d->response_due || d->waiting_to_send || xReadBe32(data.data + 4) != d->transaction)
      continue;
    BtTracker *tracker = &d->trackers[d->current];
    if (!btSameAddress(&tracker->address, from)) continue;
    uint32_t action = xReadBe32(data.data);
    if (action == 3) {
      failed(t);
    } else if (d->udp_connect && action == 0 && data.len >= 16) {
      tracker->connection = xReadBe64(data.data + 8);
      tracker->expires    = btAfter(s->now, 60 * BT_SECOND);
      d->response_due = d->attempt = 0;
    } else if (!d->udp_connect && action == 1 && data.len >= 20 &&
               (d->stopping || compactPeers(t, (BtSpan){data.data + 20, data.len - 20},
                                            from->family == 4 ? 6 : 18))) {
      success(t, xReadBe32(data.data + 8));
    } else {
      return xErrno_InvalidArg;
    }
    btProgress(t);
    return xErrno_Ok;
  }
  return xErrno_NotFound;
}

void btTrackerTimer(BtTorrent *t, uint64_t *deadline, bool expire) {
  BtDiscovery *d = t->discovery;
  if (!d->tracker_count || d->pending) return;
  uint64_t now = t->session->now;
  if (d->response_due) {
    if (expire && d->response_due <= now) {
      d->response_due = 0;
      if (d->waiting_to_send) {
        btDropPackets(t, xBtEndpoint_Tracker);
        d->waiting_to_send = false;
        failed(t);
      } else if (d->stopping || ++d->attempt > 2)
        failed(t);
      btProgress(t);
    } else
      btDeadline(deadline, d->response_due);
  } else if (!d->stopping && btOnline(t)) {
    if (d->retry > now)
      btDeadline(deadline, d->retry);
    else {
      const BtTracker *tracker = &d->trackers[d->current];
      for (unsigned i = 0; i < 2; ++i)
        if (tracker->due[i] > now) btDeadline(deadline, tracker->due[i]);
    }
  }
}
