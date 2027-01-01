/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "discovery_private.h"

#include <x/crypto/hmac_sha256.h>

#define BT_DHT_K        8
#define BT_DHT_CONTACTS 32
#define BT_DHT_RECORDS  256
#define BT_DHT_QUERIES  96
#define BT_DHT_PARALLEL 3

typedef struct {
  xBtAddress address;
  uint8_t    id[20];
  uint64_t   expires;
} Contact;

typedef struct {
  uint8_t    id[20];
  Contact    buckets[160][BT_DHT_K];
  xBtAddress seeds[16];
  unsigned   count;
} Table;

typedef struct {
  xBtAddress address;
  uint8_t    hash[20];
  uint64_t   expires;
} Record;

typedef struct {
  xList        link;
  xBtTorrentId torrent;
  xBtInfoHash  hash;
  uint8_t      family;
  Contact      nodes[BT_DHT_CONTACTS];
  size_t       count;
  unsigned     pending;
  uint64_t     refresh;
} Lookup;

typedef struct {
  Lookup    *lookup;
  xBtAddress destination;
  uint32_t   tid;
  uint64_t   expires;
  bool       announce;
} Query;

struct BtDht {
  Table    tables[2];
  Query    queries[BT_DHT_QUERIES];
  Record   records[BT_DHT_RECORDS];
  xList    lookups;
  uint64_t rate_window;
  uint32_t replies;
};

static xErrno initialize(BtSession *s) {
  if (s->dht) return xErrno_Ok;
  BtDht *dht = calloc(1, sizeof(*dht));
  if (!dht) return xErrno_NoMemory;
  xListInit(&dht->lookups);
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t       digest[32];
    const uint8_t context[] = {'d', 'h', 't', (uint8_t)(4 + i * 2)};
    xErrno        err       = xHmacSha256(s->config.seed, 32, context, sizeof(context), digest);
    if (err) {
      free(dht);
      return err;
    }
    memcpy(dht->tables[i].id, digest, 20);
  }
  s->dht = dht;
  return xErrno_Ok;
}

static void remember(BtSession *s, const xBtAddress *address, const uint8_t *id) {
  Table   *table = &s->dht->tables[address->family == 6];
  unsigned bit   = 0;
  while (bit < 160 && btTest(table->id, bit) == btTest(id, bit))
    ++bit;
  if (bit == 160) return;
  Contact *slot = NULL;
  for (unsigned i = 0; i < BT_DHT_K; ++i) {
    Contact *node = &table->buckets[bit][i];
    if (node->expires <= s->now)
      slot = node;
    else if (btSameAddress(address, &node->address) || !memcmp(node->id, id, 20)) {
      slot = node;
      break;
    }
  }
  if (!slot) return;
  slot->address = *address;
  memcpy(slot->id, id, 20);
  slot->expires = btAfter(s->now, 900 * BT_SECOND);
}

static bool closer(const uint8_t *a, const uint8_t *b, const uint8_t *target) {
  for (unsigned i = 0; i < 20; ++i)
    if (a[i] != b[i]) return (a[i] ^ target[i]) < (b[i] ^ target[i]);
  return false;
}

static void insert(Contact *nodes, size_t *count, size_t max, Contact item, const uint8_t *hash) {
  size_t at = *count;
  for (size_t i = 0; i < *count; ++i) {
    if (btSameAddress(&nodes[i].address, &item.address)) return;
    if (at == *count && closer(item.id, nodes[i].id, hash)) at = i;
  }
  if (at >= max) return;
  if (*count < max) ++*count;
  memmove(nodes + at + 1, nodes + at, (*count - at - 1) * sizeof(*nodes));
  nodes[at] = item;
}

static size_t nearest(BtSession *s, uint8_t family, const uint8_t *hash, Contact *nodes) {
  Table *table = &s->dht->tables[family == 6];
  size_t count = 0;
  for (unsigned i = 0; i < 160; ++i) {
    for (unsigned j = 0; j < BT_DHT_K; ++j) {
      Contact item = table->buckets[i][j];
      if (item.expires <= s->now) continue;
      item.expires = 0;
      insert(nodes, &count, BT_DHT_K, item, hash);
    }
  }
  return count;
}

static void restart(BtSession *s, Lookup *search) {
  Table *table  = &s->dht->tables[search->family == 6];
  search->count = nearest(s, search->family, search->hash.bytes, search->nodes);
  for (unsigned i = 0; i < table->count; ++i) {
    Contact item = {.address = table->seeds[i]};
    insert(search->nodes, &search->count, BT_DHT_CONTACTS, item, search->hash.bytes);
  }
  search->refresh = btAfter(s->now, 300 * BT_SECOND);
}

xErrno xBtAddDhtNode(xBtSession handle, const xBtAddress *node) {
  BtSession *s = handle;
  if (!s || !btAddressValid(node)) return xErrno_InvalidArg;
  if (!s->config.enable_dht) return xErrno_NotSupported;
  if (s->write.id || s->closing) return xErrno_InvalidState;
  xErrno err = initialize(s);
  if (err) return err;
  Table *table = &s->dht->tables[node->family == 6];
  for (unsigned i = 0; i < table->count; ++i)
    if (btSameAddress(node, &table->seeds[i])) return xErrno_Ok;
  if (table->count == 16) return xErrno_Busy;
  table->seeds[table->count++] = *node;
  Lookup *search;
  xListForEachEntry(search, &s->dht->lookups, link) {
    if (search->family != node->family) continue;
    insert(search->nodes, &search->count, BT_DHT_CONTACTS, (Contact){.address = *node},
           search->hash.bytes);
  }
  return xErrno_Ok;
}

void btDhtStop(BtTorrent *t) {
  BtDht *dht = t->session->dht;
  if (!dht) return;
  btDropPackets(t, xBtEndpoint_Dht);
  for (unsigned i = 0; i < BT_DHT_QUERIES; ++i) {
    Query *q = &dht->queries[i];
    if (q->lookup && q->lookup->torrent == t->stats.id) q->lookup = NULL;
  }
  Lookup *search, *next;
  xListForEachEntrySafe(search, next, &dht->lookups, link) {
    if (search->torrent != t->stats.id) continue;
    xListDel(&search->link);
    free(search);
  }
}

static bool searching(BtDht *dht, xBtTorrentId torrent, uint8_t family, const xBtInfoHash *hash) {
  Lookup *search;
  xListForEachEntry(search, &dht->lookups, link) {
    if (search->torrent == torrent && search->family == family && btHashEqual(&search->hash, hash))
      return true;
  }
  return false;
}

void btDhtStart(BtTorrent *t) {
  BtSession *s   = t->session;
  xErrno     err = initialize(s);
  if (err) {
    s->error = err;
    return;
  }
  // Metadata can add a second identity to an active magnet. Keep the first
  // lookup, including its pending transactions and next announce deadline.
  for (unsigned i = 0; i < 4; ++i) {
    const xBtInfoHash *hash   = (i & 1) ? &t->v2 : &t->v1;
    uint8_t            family = i < 2 ? 4 : 6;
    if (!hash->kind || searching(s->dht, t->stats.id, family, hash)) continue;
    Lookup *search = calloc(1, sizeof(*search));
    if (!search) {
      s->error = xErrno_NoMemory;
      return;
    }
    search->hash    = *hash;
    search->torrent = t->stats.id;
    search->family  = family;
    restart(s, search);
    xListAddTail(&s->dht->lookups, &search->link);
  }
}

void btDhtFree(BtSession *s) {
  free(s->dht);
}

static bool query(BtSession *s, Lookup *search, const xBtAddress *to, BtSpan token) {
  BtDht *dht  = s->dht;
  Query *slot = NULL;
  for (unsigned i = 0; i < BT_DHT_QUERIES; ++i) {
    if (dht->queries[i].lookup) continue;
    slot = &dht->queries[i];
    break;
  }
  if (!slot) return false;
  uint8_t  data[512], tid[4];
  uint32_t id = btRandom(s);
  xWriteBe32(tid, id);
  BtWriter w = {.data = data, .cap = sizeof(data)};
  btText(&w, "d1:ad2:id20:");
  btPut(&w, dht->tables[to->family == 6].id, 20);
  btText(&w, "9:info_hash20:");
  btPut(&w, search->hash.bytes, 20);
  if (token.len) {
    btText(&w, "4:port");
    btInteger(&w, s->config.listen_port);
    btText(&w, "5:token");
    btString(&w, token);
    btText(&w, "e1:q13:announce_peer");
  } else {
    btText(&w, "e1:q9:get_peers");
  }
  btText(&w, "1:t4:");
  btPut(&w, tid, 4);
  btText(&w, "1:y1:qe");
  if (w.error || btDatagram(s, xBtEndpoint_Dht, to, search->torrent, (BtSpan){data, w.len}))
    return false;
  *slot = (Query){.lookup      = search,
                  .destination = *to,
                  .tid         = id,
                  .announce    = token.len != 0,
                  .expires     = btAfter(s->now, 8 * BT_SECOND)};
  ++search->pending;
  return true;
}

void btDhtTimer(BtSession *s, uint64_t *deadline, bool expire) {
  if (!s->dht) return;
  bool room = false;
  for (unsigned i = 0; i < BT_DHT_QUERIES; ++i) {
    Query *q = &s->dht->queries[i];
    if (q->lookup && expire && q->expires <= s->now) {
      --q->lookup->pending;
      q->lookup = NULL;
    }
    if (q->lookup)
      btDeadline(deadline, q->expires);
    else
      room = true;
  }
  Lookup *search;
  xListForEachEntry(search, &s->dht->lookups, link) {
    if (expire && search->refresh <= s->now && !search->pending) restart(s, search);
    if (!search->pending) btDeadline(deadline, search->refresh);
    if (!room || s->packet_count >= 128) continue;
    for (size_t j = 0; j < search->count && search->pending < BT_DHT_PARALLEL; ++j) {
      Contact *node = &search->nodes[j];
      if (node->expires) continue;
      if (!expire) {
        btDeadline(deadline, s->now);
        break;
      }
      if (!query(s, search, &node->address, (BtSpan){0})) break;
      node->expires = search->refresh;
    }
  }
}

static void getNodes(Lookup *search, const BtNode *nodes, size_t stride) {
  if (!nodes || nodes->kind != BT_STR || nodes->str.len % stride) return;
  for (size_t i = 0; i < nodes->str.len; i += stride) {
    const uint8_t *data = nodes->str.data + i;
    Contact        node = {0};
    if (!btCompact((BtSpan){data + 20, stride - 20}, &node.address)) continue;
    memcpy(node.id, data, 20);
    insert(search->nodes, &search->count, BT_DHT_CONTACTS, node, search->hash.bytes);
  }
}

static bool exact(const BtNode *node, size_t n) {
  return node && node->kind == BT_STR && node->str.len == n;
}

static xErrno response(BtSession *s, const xBtAddress *from, const BtNode *dict, BtSpan tid) {
  if (tid.len != 4) return xErrno_NotFound;
  for (unsigned i = 0; i < BT_DHT_QUERIES; ++i) {
    Query *q = &s->dht->queries[i];
    if (!q->lookup || q->tid != xReadBe32(tid.data) || !btSameAddress(from, &q->destination))
      continue;
    Lookup *search = q->lookup;
    --search->pending;
    q->lookup = NULL;
    if (!dict) return xErrno_Ok;
    const BtNode *id = btGet(dict, "id");
    if (!exact(id, 20)) return xErrno_InvalidArg;
    remember(s, from, id->str.data);
    if (q->announce) return xErrno_Ok;
    BtTorrent *t = btFind(s, search->torrent);
    if (!t || !btPublic(t)) return xErrno_NotFound;
    bool v6 = from->family == 6;
    getNodes(search, btGet(dict, v6 ? "nodes6" : "nodes"), v6 ? 38 : 26);
    const BtNode *values = btGet(dict, "values");
    if (values && values->kind == BT_LIST) {
      const BtNode *node = values + 1;
      for (size_t j = 0; j < values->count; ++j, node = btNext(node)) {
        xBtPeer peer = {.identity = search->hash.kind};
        if (node->kind == BT_STR && btCompact(node->str, &peer.address))
          btCandidate(t, &peer, BT_DHT, 0);
      }
    }
    const BtNode *token = btGet(dict, "token");
    if (s->config.listen_port && token && token->kind == BT_STR && token->str.len &&
        token->str.len <= 128)
      query(s, search, from, token->str);
    return xErrno_Ok;
  }
  return xErrno_NotFound;
}

static bool tokenFor(BtSession *s, const xBtAddress *from, uint64_t epoch, uint8_t out[32]) {
  uint8_t input[25] = {from->family};
  memcpy(input + 1, from->ip, from->family == 4 ? 4 : 16);
  xWriteBe64(input + 17, epoch);
  return !xHmacSha256(s->config.seed, 32, input, sizeof(input), out);
}

static bool rememberPeer(BtSession *s, const BtNode *args, xBtAddress peer, const uint8_t *hash,
                         uint64_t epoch) {
  const BtNode *token = btGet(args, "token");
  uint8_t       expected[32];
  if (!exact(token, 12) || !tokenFor(s, &peer, epoch, expected)) return false;
  if (memcmp(expected, token->str.data, 12) &&
      (!epoch || !tokenFor(s, &peer, epoch - 1, expected) || memcmp(expected, token->str.data, 12)))
    return false;
  const BtNode *implied = btGet(args, "implied_port");
  if (!implied || implied->kind != BT_INT || !implied->integer) {
    const BtNode *port = btGet(args, "port");
    if (!port || port->kind != BT_INT || port->integer < 1 || port->integer > 65535) return false;
    peer.port = (uint16_t)port->integer;
  }
  Record *slot = &s->dht->records[0];
  for (size_t i = 0; i < BT_DHT_RECORDS; ++i) {
    Record *item = &s->dht->records[i];
    if (!memcmp(hash, item->hash, 20) && btSameAddress(&item->address, &peer)) {
      slot = item;
      break;
    }
    if (item->expires < slot->expires) slot = item;
  }
  memcpy(slot->hash, hash, 20);
  slot->address = peer;
  slot->expires = btAfter(s->now, 1800 * BT_SECOND);
  return true;
}

static bool wanted(const BtNode *want, uint8_t family, uint8_t source) {
  if (!want || want->kind != BT_LIST) return family == source;
  const BtNode *item = want + 1;
  for (size_t i = 0; i < want->count; ++i, item = btNext(item))
    if (item->kind == BT_STR && btEqual(item->str, family == 4 ? "n4" : "n6")) return true;
  return false;
}

static void sendNodes(BtSession *s, BtWriter *w, uint8_t family, const uint8_t *target) {
  Contact nodes[BT_DHT_K];
  uint8_t data[BT_DHT_K * 38];
  size_t  count = nearest(s, family, target, nodes);
  size_t  n     = 0;
  for (size_t i = 0; i < count; ++i) {
    memcpy(data + n, nodes[i].id, 20);
    n += 20;
    n += btPack(data + n, &nodes[i].address);
  }
  btText(w, family == 4 ? "5:nodes" : "6:nodes6");
  btString(w, (BtSpan){data, n});
}

static xErrno answer(BtSession *s, const xBtAddress *from, const BtNode *dict, BtSpan tid) {
  const BtNode *args   = btGet(dict, "a");
  const BtNode *method = btGet(dict, "q");
  const BtNode *id     = btGet(args, "id");
  if (!exact(id, 20) || !method || method->kind != BT_STR) return xErrno_InvalidArg;
  bool get      = btEqual(method->str, "get_peers");
  bool find     = btEqual(method->str, "find_node");
  bool announce = btEqual(method->str, "announce_peer");
  if (!get && !find && !announce && !btEqual(method->str, "ping")) return xErrno_NotSupported;
  const BtNode *hash = btGet(args, find ? "target" : "info_hash");
  if ((get || find || announce) && !exact(hash, 20)) return xErrno_InvalidArg;
  if (s->now >= s->dht->rate_window) {
    s->dht->replies     = 0;
    s->dht->rate_window = btAfter(s->now, BT_SECOND);
  }
  if (s->dht->replies >= 64) return xErrno_Busy;
  ++s->dht->replies;
  uint64_t epoch = s->now / (300 * BT_SECOND);
  if (announce && !rememberPeer(s, args, *from, hash->str.data, epoch)) return xErrno_InvalidArg;
  uint8_t  data[1024];
  BtWriter w = {.data = data, .cap = sizeof(data)};
  btText(&w, "d1:rd2:id20:");
  btPut(&w, s->dht->tables[from->family == 6].id, 20);
  if (get || find) {
    const BtNode *want = btGet(args, "want");
    if (wanted(want, 4, from->family)) sendNodes(s, &w, 4, hash->str.data);
    if (wanted(want, 6, from->family)) sendNodes(s, &w, 6, hash->str.data);
  }
  if (get) {
    uint8_t token[32];
    if (!tokenFor(s, from, epoch, token)) return xErrno_SysError;
    btText(&w, "5:token12:");
    btPut(&w, token, 12);
    unsigned count = 0;
    for (size_t i = 0; i < BT_DHT_RECORDS && count < 16; ++i) {
      const Record *record = &s->dht->records[i];
      if (record->expires <= s->now || record->address.family != from->family ||
          memcmp(record->hash, hash->str.data, 20))
        continue;
      if (!count++) btText(&w, "6:valuesl");
      uint8_t address[18];
      size_t  len = btPack(address, &record->address);
      btString(&w, (BtSpan){address, len});
    }
    if (count) btText(&w, "e");
  }
  btText(&w, "e1:t");
  btString(&w, tid);
  btText(&w, "1:y1:re");
  if (w.error) return w.error;
  return btDatagram(s, xBtEndpoint_Dht, from, 0, (BtSpan){data, w.len});
}

xErrno btDhtInput(BtSession *s, const xBtAddress *from, BtSpan packet) {
  if (packet.len > 4096) return xErrno_InvalidArg;
  xErrno err = initialize(s);
  if (err) return err;
  BtDoc doc;
  err = btDecode(packet, 512, 0, &doc);
  if (err) return err;
  const BtNode *tid  = btGet(doc.root, "t");
  const BtNode *type = btGet(doc.root, "y");
  if (!tid || tid->kind != BT_STR || !tid->str.len || tid->str.len > 32 || !exact(type, 1) ||
      doc.root->raw.len != packet.len)
    err = xErrno_InvalidArg;
  else if (btEqual(type->str, "q"))
    err = answer(s, from, doc.root, tid->str);
  else if (btEqual(type->str, "r") || btEqual(type->str, "e"))
    err = response(s, from, btGet(doc.root, "r"), tid->str);
  else
    err = xErrno_InvalidArg;
  btDocFree(&doc);
  return err;
}
