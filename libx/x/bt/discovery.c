/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "discovery_private.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

bool btCompact(BtSpan data, xBtAddress *address) {
  if (data.len != 6 && data.len != 18) return false;
  *address =
    (xBtAddress){.family = data.len == 6 ? 4 : 6, .port = xReadBe16(data.data + data.len - 2)};
  memcpy(address->ip, data.data, data.len - 2);
  return address->port != 0;
}

size_t btPack(uint8_t *out, const xBtAddress *address) {
  size_t size = address->family == 4 ? 4 : 16;
  memcpy(out, address->ip, size);
  xWriteBe16(out + size, address->port);
  return size + 2;
}

bool btNumeric(const char *text, uint16_t port, xBtAddress *address) {
  *address = (xBtAddress){.port = port};
  if (inet_pton(AF_INET, text, address->ip) == 1)
    address->family = 4;
  else if (inet_pton(AF_INET6, text, address->ip) == 1)
    address->family = 6;
  else
    return false;
  return true;
}

bool btSplitHost(const char *text, char host[256], uint16_t *port) {
  const char *end;
  const char *digits;
  if (*text == '[') {
    end = strchr(++text, ']');
    if (!end || end[1] != ':') return false;
    digits = end + 2;
  } else {
    end = strchr(text, ':');
    if (!end) return false;
    digits = end + 1;
  }
  size_t n = (size_t)(end - text);
  if (!n || n > 255) return false;
  for (size_t i = 0; i < n; ++i) {
    if ((unsigned char)text[i] <= 32 || text[i] == '/' || text[i] == '@' || text[i] == '?')
      return false;
  }
  unsigned value = 0;
  while (*digits >= '0' && *digits <= '9') {
    value = value * 10 + (unsigned)(*digits++ - '0');
    if (value > UINT16_MAX) return false;
  }
  if (!value || (*digits && *digits != '/' && *digits != '?')) return false;
  memcpy(host, text, n);
  host[n] = 0;
  *port   = (uint16_t)value;
  return true;
}

static char *copyText(const char *text) {
  size_t size = strlen(text) + 1;
  char  *copy = malloc(size);
  if (copy) memcpy(copy, text, size);
  return copy;
}

static int scheme(const char *url) {
  if (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)) return BT_HTTP;
  if (!strncmp(url, "udp://", 6)) return BT_UDP;
  if (!strncmp(url, "ws://", 5) || !strncmp(url, "wss://", 6)) return BT_WEBSOCKET;
  return -1;
}

static xErrno addTracker(BtTorrent *t, const char *url, uint32_t tier) {
  BtDiscovery *d = t->discovery;
  if (!url || strlen(url) > BT_MAX_URL || strpbrk(url, "\r\n#")) return xErrno_InvalidArg;
  int transport = scheme(url);
  if (transport == -1 || (transport == BT_WEBSOCKET && !t->session->config.enable_webtorrent))
    return xErrno_NotSupported;
  for (size_t i = 0; i < d->tracker_count; ++i)
    if (!strcmp(d->trackers[i].url, url)) return xErrno_Ok;
  if (d->tracker_count == BT_TRACKERS) return xErrno_Busy;
  BtTracker tracker = {.tier = tier, .scheme = (BtScheme)transport};
  if (transport == BT_UDP) {
    char     host[256];
    uint16_t port;
    if (!btSplitHost(url + 6, host, &port)) return xErrno_InvalidArg;
    btNumeric(host, port, &tracker.address);
  }
  tracker.url = copyText(url);
  if (!tracker.url) return xErrno_NoMemory;
  size_t pos   = d->tracker_count++;
  size_t first = pos;
  while (first && d->trackers[first - 1].tier == tier)
    --first;
  if (first != pos) {
    size_t swap      = first + btRandom(t->session) % (pos - first + 1);
    d->trackers[pos] = d->trackers[swap];
    pos              = swap;
  }
  d->trackers[pos] = tracker;
  return xErrno_Ok;
}

xErrno btCandidate(BtTorrent *t, const xBtPeer *source, BtSource origin, xBtConnId via) {
  BtDiscovery *d = t->discovery;
  BtSession   *s = t->session;
  if (source && source->transport == xBtTransport_WebRtc && !s->config.enable_webtorrent)
    return xErrno_NotSupported;
  if (!source || !btAddressValid(&source->address) ||
      (source->transport != xBtTransport_Tcp && source->transport != xBtTransport_Utp) ||
      (source->identity && source->identity != t->v1.kind && source->identity != t->v2.kind))
    return xErrno_InvalidArg;
  if (source->transport == xBtTransport_Utp && !s->config.enable_utp) return xErrno_NotSupported;
  if (btPrivate(t) && origin != BT_TRACKER) return xErrno_InvalidState;
  if (!btPublic(t) && (origin == BT_DHT || origin == BT_PEX || origin == BT_RENDEZVOUS))
    return xErrno_InvalidState;
  BtLink *sender = NULL;
  if (origin == BT_PEX) {
    sender = btLink(s, via);
    if (!sender || sender->closing || sender->torrent != t) return xErrno_InvalidState;
    if (!sender->pex_sources) {
      sender->pex_sources = calloc((s->config.max_candidates + 7) / 8, 1);
      if (!sender->pex_sources) return xErrno_NoMemory;
    }
  }
  uint32_t slot = d->count;
  for (uint32_t i = 0; i < d->count; ++i) {
    BtCandidate *item = &d->peers[i];
    if (!item->sources && !item->conn) {
      slot = i;
      continue;
    }
    if (item->peer.transport == source->transport &&
        btSameAddress(&item->peer.address, &source->address)) {
      slot = i;
      break;
    }
  }
  if (slot == s->config.max_candidates) return xErrno_Busy;
  if (slot == d->count) ++d->count;
  BtCandidate *item = &d->peers[slot];
  if (!item->sources && !item->conn) *item = (BtCandidate){.peer = *source};
  if (sender) btSet(sender->pex_sources, slot, true);
  item->sources |= origin;
  if (source->identity == xBtHashKind_V2) item->peer.identity = xBtHashKind_V2;
  if (sender) item->via = via;
  if (origin == BT_RENDEZVOUS || origin == BT_MANUAL) item->due = 0;
  return xErrno_Ok;
}

xErrno xBtAddPeer(xBtSession handle, xBtTorrentId id, const xBtPeer *peer) {
  BtSession *s = handle;
  if (!s || !peer) return xErrno_InvalidArg;
  if (s->closing || s->write.id) return xErrno_InvalidState;
  BtTorrent *t = btFind(s, id);
  if (!t || t->stats.state >= xBtState_Failed) return xErrno_NotFound;
  return btCandidate(t, peer, BT_MANUAL, 0);
}

// Candidate slots are stable while any source references them. A PEX drop
// revokes only the sending connection's claim, even for a shared address.
static void forgetSource(BtLink *sender, uint32_t index) {
  if (!sender->pex_sources || !btTest(sender->pex_sources, index)) return;
  btSet(sender->pex_sources, index, false);
  BtCandidate *item = &sender->torrent->discovery->peers[index];
  if (item->via != sender->id) return;
  BtLink *other;
  xListForEachEntry(other, &sender->session->links, link) {
    if (other->torrent != sender->torrent || other->closing || !other->pex_sources) continue;
    if (btTest(other->pex_sources, index)) {
      item->via = other->id;
      return;
    }
  }
  item->via = 0;
  item->sources &= ~BT_PEX;
}

void btForgetPeer(BtLink *sender, const xBtAddress *address) {
  BtDiscovery *d = sender->torrent->discovery;
  for (uint32_t i = 0; i < d->count; ++i) {
    if (btSameAddress(address, &d->peers[i].peer.address)) forgetSource(sender, i);
  }
}

bool btTrackerAllows(const BtTorrent *t, const BtLink *peer) {
  // xBtAttach binds a tracker-negotiated channel directly to its torrent.
  // There is no IP candidate to look up. xBtAccept can also carry WebRTC.
  if (peer->tracker_attached) return peer->torrent == t;
  const BtDiscovery *d = t->discovery;
  for (uint32_t i = 0; i < d->count; ++i) {
    const BtCandidate *item = &d->peers[i];
    if ((item->sources & BT_TRACKER) && btSameAddress(&peer->peer.address, &item->peer.address))
      return true;
  }
  return false;
}

static xErrno addHost(BtTorrent *t, const char *text) {
  char     host[256];
  uint16_t port;
  if (!btSplitHost(text, host, &port)) return xErrno_InvalidArg;
  xBtPeer peer = {0};
  if (btNumeric(host, port, &peer.address)) return btCandidate(t, &peer, BT_MANUAL, 0);
  BtDiscovery *d     = t->discovery;
  BtHost      *entry = &d->hosts[d->host_count++];
  entry->port        = port;
  entry->name        = copyText(host);
  return entry->name ? xErrno_Ok : xErrno_NoMemory;
}

xErrno btDiscoveryInit(BtTorrent *t, const BtMagnet *magnet) {
  BtDiscovery *d = calloc(1, sizeof(*d));
  if (!d) return xErrno_NoMemory;
  t->discovery = d;
  d->key       = btRandom(t->session);
  d->peers     = calloc(t->session->config.max_candidates, sizeof(*d->peers));
  if (!d->peers) return xErrno_NoMemory;
  bool unsupported = false;
  for (size_t i = 0; i < t->options.tracker_count; ++i) {
    xErrno err = addTracker(t, t->options.trackers[i], 0);
    if (err) return err;
  }
  size_t count = magnet ? magnet->tracker_count : t->meta->info.tracker_count;
  // An explicit tracker-only list is an allowlist. Do not extend it with
  // endpoints from a URI or an outer, unsigned announce-list.
  if (t->options.discovery == xBtDiscovery_TrackerOnly && d->tracker_count) count = 0;
  for (size_t i = 0; i < count; ++i) {
    const char *url  = magnet ? magnet->trackers[i] : t->meta->trackers[i].url;
    uint32_t    tier = magnet ? (uint32_t)i : t->meta->trackers[i].tier;
    xErrno      err  = addTracker(t, url, tier + 1);
    if (err == xErrno_NotSupported) unsupported = true;
    if (err == xErrno_NoMemory) return err;
  }
  if (!btPrivate(t)) {
    for (size_t i = 0; i < t->options.peer_count; ++i) {
      xErrno err = btCandidate(t, &t->options.peers[i], BT_MANUAL, 0);
      if (err) return err;
    }
    if (magnet) {
      for (size_t i = 0; i < magnet->peer_count; ++i) {
        xErrno err = addHost(t, magnet->peers[i]);
        if (err) return err;
      }
    }
  }
  if ((magnet || btPrivate(t) || (unsupported && !t->options.seed && !t->options.check_existing)) &&
      !d->tracker_count && !d->count && !d->host_count &&
      !(btPublic(t) && t->session->config.enable_dht))
    return unsupported ? xErrno_NotSupported : xErrno_NotFound;
  return xErrno_Ok;
}

void btDropPackets(BtTorrent *t, xBtEndpoint endpoint) {
  BtPacket *packet, *next;
  xListForEachEntrySafe(packet, next, &t->session->datagrams, link) {
    if (packet->torrent != t->stats.id || packet->endpoint != endpoint) continue;
    xListDel(&packet->link);
    --t->session->packet_count;
    free(packet);
  }
}

void btDiscoveryFree(BtTorrent *t) {
  BtDiscovery *d = t->discovery;
  if (!d) return;
  btDhtStop(t);
  btDropPackets(t, xBtEndpoint_Tracker);
  for (size_t i = 0; i < d->tracker_count; ++i)
    free(d->trackers[i].url);
  for (size_t i = 0; i < d->host_count; ++i)
    free(d->hosts[i].name);
  free(d->peers);
  free(d);
  t->discovery = NULL;
}

void btDiscoveryPrivate(BtTorrent *t) {
  btDhtStop(t);
  BtDiscovery *d = t->discovery;
  if (!d->tracker_count) {
    btStop(t, xBtState_Failed, btError(t, xBtErrorKind_NoDiscoverySource, xErrno_NotFound));
    return;
  }
  BtLink *peer;
  xListForEachEntry(peer, &t->session->links, link) {
    if (peer->torrent == t && !btTrackerAllows(t, peer)) btDisconnect(peer);
  }
  for (uint32_t i = 0; i < d->count; ++i) {
    d->peers[i].sources &= BT_TRACKER;
    d->peers[i].via = 0;
  }
}

void btDiscoveryStart(BtTorrent *t) {
  if (!btOnline(t)) return;
  BtDiscovery *d = t->discovery;
  d->stopping    = false;
  d->retry       = 0;
  for (uint32_t i = 0; i < d->count; ++i)
    d->peers[i].due = 0;
  if (btPublic(t) && t->session->config.enable_dht) btDhtStart(t);
}

void btDiscoveryStop(BtTorrent *t) {
  BtDiscovery *d = t->discovery;
  if (!d || d->stopping) return;
  btDhtStop(t);
  d->stopping = true;
  d->retry    = 0;
  // Publishing followed immediately by close must not restart an in-flight
  // completed/stopped transaction or re-emit it with a new transaction ID.
  if (d->announce.event == xBtAnnounceEvent_Completed && (d->pending || d->response_due)) {
    if (d->response_due) btDeadline(&d->response_due, btAfter(t->session->now, 2 * BT_SECOND));
    return;
  }
  btDropPackets(t, xBtEndpoint_Tracker);
  d->waiting_to_send = false;
  d->response_due    = 0;
  d->attempt         = 0;
  BtWork *job;
  xListForEachEntry(job, &t->session->jobs,
                    link) if (job->info.torrent == t->stats.id &&
                              job->info.kind <= xBtJobKind_WebSocketAnnounce) job->cancel = true;
}

bool btStopping(BtTorrent *t) {
  BtDiscovery *d = t->discovery;
  if (!d || !d->stopping) return false;
  for (size_t i = 0; i < d->tracker_count; ++i)
    if (d->trackers[i].started[0] || d->trackers[i].started[1]) return true;
  return false;
}

void btRetryHybrid(BtLink *peer) {
  // A btih-only magnet could not advertise the v2 identity on the first
  // handshake. Redial once after verifying the full hybrid info dictionary.
  BtDiscovery *d = peer->torrent->discovery;
  for (uint32_t i = 0; i < d->count; ++i) {
    BtCandidate *item = &d->peers[i];
    if (item->conn != peer->id) continue;
    btDisconnect(peer);
    item->due = 0;
    return;
  }
}

void btPeerLost(BtLink *peer) {
  BtTorrent   *t = peer->torrent;
  BtDiscovery *d = t->discovery;
  for (uint32_t i = 0; i < d->count; ++i) {
    BtCandidate *item = &d->peers[i];
    forgetSource(peer, i);
    if (item->conn != peer->id) continue;
    item->conn     = 0;
    item->failures = peer->handshake ? 1 : BT_MIN(item->failures + 1, 8u);
    item->due      = btAfter(t->session->now, BT_SECOND << item->failures);
    bool assisted  = (item->sources & BT_RENDEZVOUS) != 0;
    item->sources &= ~BT_RENDEZVOUS;
    if (!assisted && btOnline(t) && !peer->handshake && item->via &&
        item->peer.transport == xBtTransport_Utp) {
      BtLink *via = btLink(t->session, item->via);
      if (via && !via->closing) btRendezvous(via, &item->peer.address);
    }
  }
}

BtWork *btResolve(BtTorrent *t, const char *host, uint16_t port) {
  BtBuffer *text = btBuffer(strlen(host) + 1);
  if (!text) {
    t->session->error = xErrno_NoMemory;
    return NULL;
  }
  memcpy(text->data, host, text->size);
  BtWork *job = btJob(t, xBtJobKind_Resolve, text);
  btBufferRelease(text);
  if (job) {
    job->info.name        = (const char *)job->buffer->data;
    job->info.port        = port;
    job->info.deadline_ns = btAfter(t->session->now, 10 * BT_SECOND);
  }
  return job;
}

static bool needsPeers(BtTorrent *t) {
  if (!btOnline(t)) return false;
  if (!t->meta) return true;
  if (t->stats.state == xBtState_Checking) return t->proofs != NULL;
  if (t->stats.state != xBtState_Active) return false;
  return t->options.mode != xBtMode_OnDemand || btUrgent(t, NULL) != UINT32_MAX;
}

BtWork *btNetworkJob(BtTorrent *t, uint32_t ready) {
  BtSession   *s        = t->session;
  BtDiscovery *d        = t->discovery;
  BtWork      *job      = btTrackerJob(t, ready);
  bool         download = needsPeers(t);
  if (job || !btOnline(t)) return job;
  if (download && !btPrivate(t) && (ready & XBT_JOB(xBtJobKind_Resolve))) {
    for (size_t i = 0; i < d->host_count; ++i) {
      BtHost *entry = &d->hosts[i];
      if (entry->pending || entry->due > s->now) continue;
      job = btResolve(t, entry->name, entry->port);
      if (job) entry->pending = job->info.id;
      return job;
    }
  }
  if (!(ready & XBT_JOB(xBtJobKind_Connect)) || s->link_count >= s->config.max_connections)
    return NULL;
  for (uint32_t i = 0; i < d->count; ++i) {
    uint32_t     index = (d->cursor + i) % d->count;
    BtCandidate *item  = &d->peers[index];
    if (!item->sources || item->conn || item->due > s->now) continue;
    if (!download && !(item->sources & BT_RENDEZVOUS)) continue;
    BtLink *peer = btNewLink(s, t, &item->peer);
    if (!peer) {
      s->error = xErrno_NoMemory;
      return NULL;
    }
    d->cursor  = (index + 1) % d->count;
    item->conn = peer->id;
    job        = btJob(t, xBtJobKind_Connect, NULL);
    if (!job) return NULL;
    job->info.conn        = peer->id;
    job->info.peer        = peer->peer;
    job->info.deadline_ns = btAfter(s->now, BT_HANDSHAKE_TIMEOUT);
    return job;
  }
  return NULL;
}

void btNetworkDone(BtTorrent *t, BtWork *job, const xBtJobResult *result) {
  BtDiscovery *d = t->discovery;
  if (job->info.kind == xBtJobKind_Connect) {
    BtLink *peer = btLink(t->session, job->info.conn);
    if (!peer || peer->closing) return;
    // A locally rejected submission never attempted a dial. Release the
    // reservation without charging a failed connection to this candidate.
    if (result->status == xErrno_Again) {
      for (uint32_t i = 0; i < d->count; ++i) {
        if (d->peers[i].conn != peer->id) continue;
        d->peers[i].conn = 0;
        break;
      }
    }
    if (result->status || job->cancel || !btOnline(t))
      btDisconnect(peer);
    else
      btConnected(peer);
    return;
  }
  for (size_t i = 0; i < d->host_count; ++i) {
    BtHost *entry = &d->hosts[i];
    if (entry->pending != job->info.id) continue;
    entry->pending = 0;
    if (job->cancel || btPrivate(t) || result->status == xErrno_Again) return;
    entry->due = btAfter(t->session->now, (result->status ? 30 : 600) * BT_SECOND);
    if (result->status) return;
    for (size_t j = 0; j < result->address_count && j < 32; ++j) {
      xBtPeer peer      = {.address = result->addresses[j]};
      peer.address.port = entry->port;
      btCandidate(t, &peer, BT_MANUAL, 0);
    }
    return;
  }
  btTrackerDone(t, job, result);
}

void btDiscoveryTimer(BtTorrent *t, uint64_t *deadline, bool expire) {
  btTrackerTimer(t, deadline, expire);
  if (!needsPeers(t)) return;
  BtDiscovery *d   = t->discovery;
  uint64_t     now = t->session->now;
  if (!btPrivate(t)) {
    for (size_t i = 0; i < d->host_count; ++i)
      if (!d->hosts[i].pending && d->hosts[i].due > now) btDeadline(deadline, d->hosts[i].due);
  }
  if (t->session->link_count >= t->session->config.max_connections) return;
  for (uint32_t i = 0; i < d->count; ++i) {
    const BtCandidate *item = &d->peers[i];
    if (item->sources && !item->conn && item->due > now) btDeadline(deadline, item->due);
  }
}
