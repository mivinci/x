/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "utp_private.h"

static UtpSegment *segment(uint8_t type, const uint8_t *data, size_t size) {
  UtpSegment *part = calloc(1, sizeof(*part) + size);
  if (!part) return NULL;
  part->type   = type;
  part->length = (uint16_t)size;
  if (size) memcpy(part->bytes, data, size);
  return part;
}

static void append(UtpQueue *queue, UtpSegment *item) {
  item->next = NULL;
  if (queue->tail)
    queue->tail->next = item;
  else
    queue->head = item;
  queue->tail = item;
  ++queue->count;
}

static UtpSegment *take(UtpQueue *queue) {
  UtpSegment *head = queue->head;
  queue->head      = head->next;
  if (!queue->head) queue->tail = NULL;
  --queue->count;
  return head;
}

void utpPop(UtpQueue *queue) {
  free(take(queue));
}

void xUtpConfigInit(xUtpConfig *config) {
  if (!config) return;
  *config = (xUtpConfig){.send_bytes       = 512 * 1024,
                         .receive_bytes    = 512 * 1024,
                         .max_payload      = 1200,
                         .initial_sequence = 1};
}

static xErrno create(const xUtpConfig *config, uint64_t now, xUtpSocket *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!config || !config->send_bytes || !config->receive_bytes || now == UINT64_MAX ||
      config->max_payload < UTP_MIN_WINDOW || config->max_payload > UTP_MTU)
    return xErrno_InvalidArg;
  Utp *u = calloc(1, sizeof(*u));
  if (!u) return xErrno_NoMemory;
  u->config = *config;
  u->now = u->last_receive   = now;
  u->rto                     = UTP_SECOND;
  u->stats.congestion_window = 2 * config->max_payload;
  u->stats.remote_window     = config->max_payload;
  u->sequence                = config->initial_sequence;
  u->last_ack                = (uint16_t)(u->sequence - 1);
  *out                       = u;
  return xErrno_Ok;
}

xErrno xUtpConnect(const xUtpConfig *config, uint64_t now, xUtpSocket *out) {
  xErrno err = create(config, now, out);
  if (err) return err;
  Utp        *u   = *out;
  UtpSegment *syn = segment(UTP_SYN, NULL, 0);
  if (!syn) {
    free(u);
    *out = NULL;
    return xErrno_NoMemory;
  }
  u->stats.receive_id = config->connection_id;
  u->send_id          = (uint16_t)(config->connection_id + 1);
  append(&u->transmit, syn);
  return xErrno_Ok;
}

xErrno xUtpInspect(const uint8_t *data, size_t len, xUtpPacket *out) {
  if (!out || !data || len < UTP_HEADER || len > 65507 || (data[0] & 15) != 1 ||
      (data[0] >> 4) > UTP_SYN)
    return xErrno_InvalidArg;
  out->syn        = (data[0] >> 4) == UTP_SYN;
  out->receive_id = (uint16_t)(xReadBe16(data + 2) + out->syn);
  return xErrno_Ok;
}

xErrno xUtpAccept(const xUtpConfig *config, uint64_t now, const uint8_t *syn, size_t len,
                  xUtpSocket *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  xUtpPacket packet;
  if (xUtpInspect(syn, len, &packet) || !packet.syn) return xErrno_InvalidArg;
  xErrno err = create(config, now, out);
  if (err) return err;
  Utp *u              = *out;
  u->accepting        = true;
  u->stats.receive_id = packet.receive_id;
  u->send_id          = xReadBe16(syn + 2);
  u->initial_ack = u->ack = xReadBe16(syn + 16);
  u->stats.state          = xUtpState_Connected;
  err                     = xUtpHandleDatagram(u, now, syn, len);
  if (err) {
    free(u);
    *out = NULL;
  }
  return err;
}

static xErrno enter(Utp *u, uint64_t now) {
  if (!u || now < u->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (u->borrowed) return xErrno_InvalidState;
  u->now = now;
  return u->stats.error;
}

static xErrno receive(Utp *u, uint8_t type, uint16_t seq, const uint8_t *data, size_t len) {
  u->ack_pending    = true;
  uint16_t distance = (uint16_t)(seq - u->ack);
  if (!distance || distance > UTP_MAX_PACKETS || u->stats.eof) return xErrno_Ok;
  if (len > u->config.receive_bytes - u->buffered) return xErrno_Ok;
  if (u->ordered.count + u->reordered.count >= UTP_MAX_PACKETS) return xErrno_Ok;
  UtpSegment **prev = &u->reordered.head;
  while (*prev && utpBefore((*prev)->seq, seq))
    prev = &(*prev)->next;
  if (*prev && (*prev)->seq == seq) return xErrno_Ok;
  UtpSegment *part = segment(type, data, len);
  if (!part) return xErrno_NoMemory;
  part->seq  = seq;
  part->next = *prev;
  *prev      = part;
  ++u->reordered.count;
  u->buffered += (uint32_t)len;
  while ((part = u->reordered.head) && (uint16_t)(part->seq - u->ack) == 1) {
    ++u->ack;
    take(&u->reordered);
    bool fin = part->type == UTP_FIN;
    if (part->length) {
      u->stats.readable += part->length;
      append(&u->ordered, part);
    } else
      free(part);
    if (fin) {
      u->stats.eof = true;
      break;
    }
  }
  return xErrno_Ok;
}

xErrno xUtpHandleDatagram(xUtpSocket handle, uint64_t now, const uint8_t *data, size_t len) {
  Utp   *u   = handle;
  xErrno err = enter(u, now);
  if (err) return err;
  xUtpPacket packet;
  if (xUtpInspect(data, len, &packet)) return xErrno_InvalidArg;
  if (packet.receive_id != u->stats.receive_id) return xErrno_NotFound;
  uint8_t        type      = data[0] >> 4;
  size_t         at        = UTP_HEADER;
  const uint8_t *sack      = NULL;
  size_t         sack_size = 0;
  for (uint8_t ext = data[1]; ext;) {
    if (len - at < 2 || data[at + 1] > len - at - 2) return xErrno_InvalidArg;
    size_t size = data[at + 1];
    if (ext == 1) {
      if (sack || !size || size % 4) return xErrno_InvalidArg;
      sack      = data + at + 2;
      sack_size = size;
    }
    ext = data[at];
    at += size + 2;
  }
  uint16_t seq = xReadBe16(data + 16);
  uint16_t ack = xReadBe16(data + 18);
  if (type == UTP_RESET) {
    utpFail(u, xErrno_Cancelled);
    return xErrno_Ok;
  }
  if (type == UTP_SYN && (!u->accepting || seq != u->initial_ack)) return xErrno_InvalidState;
  if (type == UTP_DATA && at == len) return xErrno_InvalidArg;
  if (u->stats.state == xUtpState_Connecting) {
    if (!u->transmit.head || !u->transmit.head->attempts || ack != u->config.initial_sequence ||
        (type != UTP_STATE && type != UTP_DATA))
      return xErrno_InvalidArg;
    u->ack         = (uint16_t)(seq - 1);
    u->stats.state = xUtpState_Connected;
  }
  u->last_receive        = now;
  u->stats.remote_window = xReadBe32(data + 12);
  u->reply_delay         = (uint32_t)(now / 1000) - xReadBe32(data + 4);
  if (u->stats.remote_window) {
    u->next_probe = 0;
    u->probe      = false;
  }
  if (type == UTP_SYN) {
    u->ack_pending = true;
    return xErrno_Ok;
  }
  utpAcknowledge(u, ack, sack, sack_size, xReadBe32(data + 8));
  if (type == UTP_DATA || type == UTP_FIN) return receive(u, type, seq, data + at, len - at);
  return xErrno_Ok;
}

xErrno xUtpRead(xUtpSocket handle, uint8_t *dst, size_t len, size_t *received) {
  Utp *u = handle;
  if (!u || !received || (!dst && len)) return xErrno_InvalidArg;
  if (u->borrowed) return xErrno_InvalidState;
  *received    = 0;
  uint32_t old = u->buffered;
  while (len && u->ordered.head) {
    UtpSegment *seg = u->ordered.head;
    size_t      n   = seg->length - seg->pos;
    if (n > len) n = len;
    memcpy(dst, seg->bytes + seg->pos, n);
    seg->pos += (uint16_t)n;
    dst += n;
    len -= n;
    *received += n;
    if (seg->pos == seg->length) utpPop(&u->ordered);
  }
  u->buffered -= (uint32_t)*received;
  u->stats.readable -= (uint32_t)*received;
  if (*received && u->config.receive_bytes - old < u->config.max_payload) u->ack_pending = true;
  if (!len || *received || u->stats.eof) return xErrno_Ok;
  return u->stats.error ? u->stats.error : xErrno_Again;
}

xErrno xUtpSend(xUtpSocket handle, const uint8_t *data, size_t len, size_t *accepted) {
  Utp *u = handle;
  if (!u || !accepted || (!data && len)) return xErrno_InvalidArg;
  *accepted = 0;
  if (u->borrowed) return xErrno_InvalidState;
  if (u->stats.state == xUtpState_Connecting) return xErrno_Again;
  if (u->stats.state != xUtpState_Connected) return xErrno_InvalidState;
  if (!len) return xErrno_Ok;
  while (len && u->stats.queued < u->config.send_bytes && u->transmit.count < UTP_MAX_PACKETS) {
    size_t n = u->config.send_bytes - u->stats.queued;
    if (n > len) n = len;
    if (n > u->config.max_payload) n = u->config.max_payload;
    UtpSegment *item = segment(UTP_DATA, data, n);
    if (!item) return *accepted ? xErrno_Ok : xErrno_NoMemory;
    append(&u->transmit, item);
    u->stats.queued += (uint32_t)n;
    data += n;
    len -= n;
    *accepted += n;
  }
  return *accepted ? xErrno_Ok : xErrno_Again;
}

static UtpSegment *nextSegment(Utp *u) {
  for (UtpSegment *item = u->transmit.head; item; item = item->next) {
    if (item->acked) continue;
    if (item->retry) return item;
    if (item->attempts) continue;
    if (!item->length) return item;
    uint32_t limit = u->stats.congestion_window;
    if (limit > u->stats.remote_window) limit = u->stats.remote_window;
    // STATE packets do not solicit a reply. Probe a lost window update
    // with one real byte, covered by the normal sequence and retry rules.
    if (!limit && u->probe && !u->stats.in_flight) limit = 1;
    if (u->stats.in_flight >= limit) {
      if (!u->stats.remote_window && !u->stats.in_flight && !u->next_probe)
        u->next_probe = utpAfter(u->now, u->rto);
      return NULL;
    }
    if (item->length <= limit - u->stats.in_flight) return item;
    if (u->stats.in_flight) return NULL;
    // Sequence numbers are assigned on first send, so an unsent segment may
    // be split to fit a smaller advertised window. A full queue also needs
    // this one extra slot to make progress. No further split is possible
    // until the head is acknowledged.
    UtpSegment *tail = segment(UTP_DATA, item->bytes + limit, item->length - limit);
    if (!tail) {
      utpFail(u, xErrno_NoMemory);
      return NULL;
    }
    tail->next = item->next;
    item->next = tail;
    if (u->transmit.tail == item) u->transmit.tail = tail;
    ++u->transmit.count;
    item->length = (uint16_t)limit;
    return item;
  }
  return NULL;
}

static size_t sackExtension(Utp *u) {
  if (!u->reordered.head) return 0;
  uint8_t *ext = u->datagram + UTP_HEADER;
  memset(ext, 0, 34);
  size_t mask = 0;
  for (UtpSegment *part = u->reordered.head; part; part = part->next) {
    uint16_t bit = (uint16_t)(part->seq - u->ack - 2);
    if (bit >= 256) break;
    ext[2 + bit / 8] |= (uint8_t)(1u << (bit & 7));
    mask = (bit / 32 + 1) * 4;
  }
  if (!mask) return 0;
  ext[1] = (uint8_t)mask;
  return mask + 2;
}

xErrno xUtpPollWrite(xUtpSocket handle, uint64_t now, xUtpWrite *out) {
  Utp   *u   = handle;
  xErrno err = enter(u, now);
  if (err || !out) return err ? err : xErrno_InvalidArg;
  UtpSegment *part =
    u->ack_pending && u->accepting && u->initial_ack == u->ack ? NULL : nextSegment(u);
  if (!part && !u->ack_pending) return u->stats.error ? u->stats.error : xErrno_Again;
  uint8_t *data  = u->datagram;
  uint8_t  type  = part ? part->type : UTP_STATE;
  uint16_t seq   = part && part->attempts ? part->seq : u->sequence;
  size_t   extra = sackExtension(u);
  data[0]        = (uint8_t)((type << 4) | 1);
  data[1]        = extra ? 1 : 0;
  xWriteBe16(data + 2, type == UTP_SYN ? u->stats.receive_id : u->send_id);
  xWriteBe32(data + 4, (uint32_t)(now / 1000));
  xWriteBe32(data + 8, u->reply_delay);
  xWriteBe32(data + 12, u->config.receive_bytes - u->buffered);
  xWriteBe16(data + 16, seq);
  xWriteBe16(data + 18, u->ack);
  size_t size = UTP_HEADER + extra;
  if (part && part->length) {
    memcpy(data + size, part->bytes, part->length);
    size += part->length;
  }
  u->borrowed = true;
  u->pending  = part;
  *out        = (xUtpWrite){data, size};
  return xErrno_Ok;
}

xErrno xUtpHandleWriteResult(xUtpSocket handle, uint64_t now, xErrno status) {
  Utp *u = handle;
  if (!u || !u->borrowed || now < u->now || now == UINT64_MAX) return xErrno_InvalidArg;
  UtpSegment *part = u->pending;
  u->now           = now;
  u->borrowed      = false;
  u->pending       = NULL;
  if (status == xErrno_Again) return xErrno_Ok;
  if (status) {
    utpFail(u, status);
    return xErrno_Ok;
  }
  u->ack_pending = u->probe = false;
  if (part) {
    if (!part->attempts) {
      part->seq = u->sequence++;
      u->stats.in_flight += part->length;
    } else {
      ++u->stats.retransmits;
    }
    ++part->attempts;
    part->sent  = now;
    part->retry = false;
  }
  return xErrno_Ok;
}

xErrno xUtpPollTimeout(xUtpSocket handle, uint64_t *deadline) {
  Utp *u = handle;
  if (!u || !deadline) return xErrno_InvalidArg;
  if (u->stats.state >= xUtpState_Closed) return xErrno_Again;
  uint64_t    at    = utpAfter(u->last_receive, 180 * UTP_SECOND);
  UtpSegment *first = u->transmit.head;
  if (first && first->attempts && !first->retry) {
    uint64_t due = utpAfter(first->sent, u->rto);
    if (due < at) at = due;
  }
  if (u->next_probe && u->next_probe < at) at = u->next_probe;
  *deadline = at;
  return xErrno_Ok;
}

xErrno xUtpHandleTimeout(xUtpSocket handle, uint64_t now) {
  Utp   *u   = handle;
  xErrno err = enter(u, now);
  if (err) return err;
  UtpSegment *first = u->transmit.head;
  if (now - u->last_receive >= 180 * UTP_SECOND)
    utpFail(u, xErrno_Timeout);
  else if (first && first->attempts && !first->retry && now - first->sent >= u->rto) {
    if (first->attempts >= 8)
      utpFail(u, xErrno_Timeout);
    else {
      first->retry               = true;
      u->stats.congestion_window = UTP_MIN_WINDOW;
      if (u->rto < 30 * UTP_SECOND) u->rto *= 2;
    }
  }
  if (u->next_probe && now >= u->next_probe) {
    u->probe      = true;
    u->next_probe = 0;
  }
  return xErrno_Ok;
}

xErrno xUtpGetStats(xUtpSocket handle, xUtpStats *out) {
  const Utp *u = handle;
  if (!u || !out) return xErrno_InvalidArg;
  *out          = u->stats;
  out->writable = u->stats.state == xUtpState_Connected && u->stats.queued < u->config.send_bytes &&
                  u->transmit.count < UTP_MAX_PACKETS;
  return xErrno_Ok;
}

xErrno xUtpClose(xUtpSocket handle) {
  Utp *u = handle;
  if (!u) return xErrno_InvalidArg;
  if (u->borrowed) return xErrno_InvalidState;
  if (u->stats.state >= xUtpState_Closing) return xErrno_Ok;
  if (u->stats.state == xUtpState_Connecting) {
    utpFail(u, xErrno_Cancelled);
    return xErrno_Ok;
  }
  UtpSegment *fin = segment(UTP_FIN, NULL, 0);
  if (!fin) return xErrno_NoMemory;
  append(&u->transmit, fin);
  u->stats.state = xUtpState_Closing;
  return xErrno_Ok;
}

void xUtpDestroy(xUtpSocket handle) {
  Utp *u = handle;
  if (!u) return;
  while (u->ordered.head)
    utpPop(&u->ordered);
  while (u->reordered.head)
    utpPop(&u->reordered);
  while (u->transmit.head)
    utpPop(&u->transmit);
  free(u);
}
