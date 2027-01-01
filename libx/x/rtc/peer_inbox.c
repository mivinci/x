/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "peer_private.h"

#include <stdlib.h>

// Each payload has one global position and one per-channel FIFO link.
// Removing a channel head never disturbs the order of the wildcard reader.
typedef struct PeerMessage {
  xList               link;
  struct PeerMessage *next;
  xRtcMessage         value;
  bool                admitted;
} PeerMessage;

typedef struct {
  xRtcChannelId id;
  PeerMessage  *first;
  PeerMessage  *last;
  bool          retired;
} PeerReads;

static uint64_t channelHash(const void *key) {
  xRtcChannelId id = *(const xRtcChannelId *)key;
  return id ^ (id >> 32);
}

static bool sameChannel(const void *lhs, const void *rhs) {
  return *(const xRtcChannelId *)lhs == *(const xRtcChannelId *)rhs;
}

static PeerReads *channelReads(PeerInbox *inbox, xRtcChannelId id) {
  if (!inbox->by_channel) {
    inbox->by_channel = xMapCreate(xMapType_Hash, 16, channelHash, sameChannel);
    if (!inbox->by_channel) return NULL;
  }
  PeerReads *reads = xMapGet(inbox->by_channel, &id);
  if (reads) return reads;
  reads = calloc(1, sizeof(*reads));
  if (!reads) return NULL;
  reads->id = id;
  if (xMapSet(inbox->by_channel, &reads->id, reads)) {
    free(reads);
    return NULL;
  }
  return reads;
}

// An active channel reuses its FIFO across reads. An old association can
// leave only non-empty FIFOs, each charged to the shared receive budget.
void peerRetireReads(PeerInbox *inbox, xRtcChannelId id) {
  PeerReads *reads = xMapGet(inbox->by_channel, &id);
  if (!reads) return;
  reads->retired = true;
  if (!reads->first) free(xMapDel(inbox->by_channel, &id));
}

void xRtcMessageRelease(xRtcMessage *msg) {
  if (!msg) return;
  xRtcDcMessageRelease(NULL, msg->data);
  *msg = (xRtcMessage){0};
}

static bool inboxFits(const RtcPeer *peer, size_t size) {
  return peer->stats.queued_incoming_messages < peer->config.max_incoming_messages &&
         size <= peer->config.max_incoming_bytes - peer->stats.queued_incoming_bytes;
}

static void inboxAdmit(RtcPeer *peer, PeerMessage *item) {
  item->admitted = true;
  xListAddTail(&peer->inbox.ready, &item->link);
  ++peer->stats.queued_incoming_messages;
  peer->stats.queued_incoming_bytes += item->value.size;
}

// An empty message occupies one byte on the wire. Keep that byte charged
// until the message enters the application queue or is read directly.
static size_t wireSize(const PeerMessage *item) {
  return item->value.size ? item->value.size : 1;
}

void peerUpdateWindow(RtcPeer *peer) {
  // A read awaiting a reset and pre-ACK data still occupy receive credit.
  // A new association inherits only complete messages in the peer inbox.
  PeerAssociation *association = &peer->association;
  xRtcDcBacklog    pending     = xRtcDcGetBacklog(association->channels);
  size_t           held        = association->held.size;
  xRtcSctpSetReceiveBacklog(association->sctp,
                            peer->inbox.backlog_count + pending.messages + (held != 0),
                            peer->inbox.backlog_bytes + pending.bytes + held);
}

xErrno peerQueueMessage(RtcPeer *peer, const xRtcDcEvent *message) {
  if (message->size > peer->config.max_incoming_bytes) return xErrno_Busy;
  PeerInbox *inbox = &peer->inbox;
  PeerReads *reads = channelReads(inbox, peerId(peer, message->channel_id));
  if (!reads) return xErrno_NoMemory;
  PeerMessage *item = malloc(sizeof(*item));
  if (!item) return xErrno_NoMemory;
  *item = (PeerMessage){.value = {reads->id, message->text, message->data, message->size}};
  if (reads->last)
    reads->last->next = item;
  else
    reads->first = item;
  reads->last = item;

  if (xListEmpty(&inbox->backlog) && inboxFits(peer, message->size)) {
    inboxAdmit(peer, item);
  } else {
    xListAddTail(&inbox->backlog, &item->link);
    ++inbox->backlog_count;
    inbox->backlog_bytes += wireSize(item);
  }
  ++peer->stats.received_messages;
  return xErrno_Ok;
}

static void releaseBacklog(PeerInbox *inbox, PeerMessage *item) {
  --inbox->backlog_count;
  inbox->backlog_bytes -= wireSize(item);
}

static void refillInbox(RtcPeer *peer) {
  PeerInbox *inbox = &peer->inbox;
  while (!xListEmpty(&inbox->backlog)) {
    PeerMessage *next = xContainerOf(inbox->backlog.next, PeerMessage, link);
    if (!inboxFits(peer, next->value.size)) break;
    xListDel(&next->link);
    releaseBacklog(inbox, next);
    inboxAdmit(peer, next);
  }
}

xErrno xRtcPeerPollRead(xRtcPeerConnection handle, xRtcChannelId id, xRtcMessage *out) {
  RtcPeer *peer = handle;
  if (!peer || !out) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  PeerInbox *inbox = &peer->inbox;
  // Every admissible message fits an empty application queue. A non-empty
  // backlog therefore always has an older message at the front of ready.
  if (xListEmpty(&inbox->ready)) return xErrno_Again;
  if (!id) id = xContainerOf(inbox->ready.next, PeerMessage, link)->value.channel_id;
  PeerReads *reads = xMapGet(inbox->by_channel, &id);
  if (!reads || !reads->first) return xErrno_Again;
  PeerMessage *item = reads->first;
  reads->first      = item->next;
  if (!reads->first) {
    reads->last = NULL;
    if (reads->retired) free(xMapDel(inbox->by_channel, &id));
  }
  size_t before = inbox->backlog_count;
  xListDel(&item->link);
  if (item->admitted) {
    --peer->stats.queued_incoming_messages;
    peer->stats.queued_incoming_bytes -= item->value.size;
  } else {
    releaseBacklog(inbox, item);
  }
  *out = item->value;
  free(item);
  refillInbox(peer);
  if (before != inbox->backlog_count && peer->association.sctp) {
    peerUpdateWindow(peer);
    if (!peer->closing) peerDrive(peer);
  }
  return xErrno_Ok;
}

static bool freeReads(const void *key, void *value, void *arg) {
  (void)key;
  (void)arg;
  PeerReads *reads = value;
  while (reads->first) {
    PeerMessage *item = reads->first;
    reads->first      = item->next;
    xRtcMessageRelease(&item->value);
    free(item);
  }
  free(reads);
  return true;
}

void peerFreeInbox(PeerInbox *inbox) {
  xMapIterate(inbox->by_channel, freeReads, NULL);
  xMapDestroy(inbox->by_channel);
}
