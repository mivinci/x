/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "datachannel_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/list.h>
#include <x/base/map.h>

#define DC_MAX_CHANNELS 1024U
#define DC_MAX_QUEUE    4096U
#define DC_MAX_MESSAGE  (256U * 1024U * 1024U)
#define DC_OPEN_SIZE    (12 + XRTC_DC_LABEL_MAX + XRTC_DC_PROTOCOL_MAX)

typedef struct DcChannel DcChannel;

typedef struct DcSend {
  struct DcSend *next;
  uint64_t       sequence;
  uint64_t       accepted_ns;
  uint32_t       ppid;
  size_t         size; // Application bytes. Empty messages have one extra wire byte.
  uint8_t        data[];
} DcSend;

typedef struct DcEvent {
  struct DcEvent *next;
  DcChannel      *channel;
  xRtcDcEvent     value;
} DcEvent;

typedef struct {
  DcEvent *first;
  DcEvent *last;
} DcEvents;

typedef struct {
  DcChannel *channel;
  uint32_t   generation;
  bool       blocked; // A failed reset cannot make a live SCTP stream reusable.
} DcStream;

struct DcChannel {
  DcChannel           *next;
  uint64_t             id;
  xList                update;
  bool                 readable;
  xRtcDcChannelOptions options;
  xRtcDcState          state;
  bool                 incoming;
  bool                 opened; // Continue accepting tail messages during a graceful close.
  bool                 has_stream;
  uint16_t             stream;
  uint32_t             generation;
  bool                 reset_accepted;
  size_t               control_size; // OPEN or ACK awaiting submission to SCTP.
  uint8_t              control[DC_OPEN_SIZE];

  DcSend  *first;
  DcSend  *last;
  size_t   queued_count;
  size_t   queued_bytes;
  size_t   outstanding;
  size_t   received;
  DcEvents early; // Hold pre-ACK data until the open notifications are queued.

  // Each control transition occurs at most once. Reserve its storage so
  // committing an ACK or a reset cannot fail halfway through delivery.
  DcEvent  notices[xRtcDcEventKind_Failed + 1];
  unsigned pending_notices;
};

typedef struct {
  DcChannel *channel;
  uint64_t   id;
  bool       blocked;
} DcOperation;

typedef struct {
  xRtcDcConfig  config;
  bool          ready;
  bool          closed;
  xRtcDcRole    role;
  uint64_t      now;
  uint64_t      next_channel;
  uint64_t      next_sequence;
  uint64_t      next_operation;
  uint64_t      buffered;
  size_t        active;
  size_t        retained;
  DcChannel    *channels;
  xMap          by_id;
  xList         updates;
  DcStream     *streams[256]; // Allocate pages only for stream IDs actually used.
  DcEvents      events;
  xRtcDcBacklog backlog;

  // Pin a rejected head across Again, even if a new control message arrives.
  DcOperation write;
  DcOperation reset;
} DcManager;

static DcChannel *dcFind(DcManager *mgr, uint64_t id) {
  if (id > UINT32_MAX) return NULL;
  return xMapGet(mgr->by_id, (void *)(uintptr_t)id);
}

// Channel updates share the lifetime of the channel. A burst costs one
// linked entry, without allocating or copying the label and protocol.
static void dcChanged(DcManager *mgr, DcChannel *ch) {
  if (xListEmpty(&ch->update)) xListAddTail(&mgr->updates, &ch->update);
}

static DcStream *dcStream(DcManager *mgr, uint16_t stream) {
  DcStream **page = &mgr->streams[stream >> 8];
  if (!*page) {
    *page = calloc(256, sizeof(**page));
    if (!*page) return NULL;
  }
  return *page + (stream & 255);
}

static bool dcLocal(DcManager *mgr, uint16_t stream) {
  return (stream & 1) == (mgr->role == xRtcDcRole_Server);
}

static void dcBind(DcManager *mgr, DcChannel *ch, uint16_t stream, DcStream *slot) {
  ch->has_stream = true;
  ch->stream     = stream;
  ch->generation = slot->generation;
  slot->channel  = ch;
  dcChanged(mgr, ch);
}

static xErrno dcAssign(DcManager *mgr, DcChannel *ch) {
  uint32_t parity = mgr->role == xRtcDcRole_Client ? 0 : 1;
  for (uint32_t i = parity; i < mgr->config.max_streams; i += 2) {
    DcStream *slot = dcStream(mgr, (uint16_t)i);
    if (!slot) return xErrno_NoMemory;
    if (!slot->channel && !slot->blocked) {
      dcBind(mgr, ch, (uint16_t)i, slot);
      return xErrno_Ok;
    }
  }
  return xErrno_Again;
}

static bool dcTerminal(const DcChannel *ch) {
  return ch->state == xRtcDcState_Closed || ch->state == xRtcDcState_Failed;
}

static xErrno dcRegister(DcManager *mgr, DcChannel *ch) {
  if (mgr->active >= mgr->config.max_channels) return xErrno_Again;
  DcChannel **tail = &mgr->channels;
  while (*tail) {
    DcChannel *old = *tail;
    if (dcTerminal(old) && !old->pending_notices && !old->outstanding) {
      *tail = old->next;
      xMapDel(mgr->by_id, (void *)(uintptr_t)old->id);
      free(old);
      --mgr->retained;
    } else {
      tail = &old->next;
    }
  }
  // Bound closed snapshots, including their unpolled notifications, while
  // allowing an immediate reopen before the previous close has been polled.
  if (mgr->retained >= 2 * mgr->config.max_channels) return xErrno_Again;
  // The peer reserves the high half of its logical ID for the association.
  if (mgr->next_channel == UINT32_MAX) return xErrno_Busy;
  ch->id = mgr->next_channel + 1;
  xListInit(&ch->update);
  xErrno err = xMapSet(mgr->by_id, (void *)(uintptr_t)ch->id, ch);
  if (err) return err;
  if (mgr->ready && !ch->incoming) {
    err = dcAssign(mgr, ch);
    if (err) {
      xMapDel(mgr->by_id, (void *)(uintptr_t)ch->id);
      return err;
    }
  }
  mgr->next_channel = ch->id;
  ch->state         = xRtcDcState_Connecting;
  *tail             = ch;
  ++mgr->active;
  ++mgr->retained;
  return xErrno_Ok;
}

static void dcAppend(DcEvents *events, DcEvent *event) {
  if (events->last)
    events->last->next = event;
  else
    events->first = event;
  events->last = event;
}

static void dcNotice(DcManager *mgr, DcChannel *ch, xRtcDcEventKind kind, xRtcDcState previous,
                     xErrno error) {
  DcEvent *event = &ch->notices[kind];
  event->channel = ch;
  event->value   = (xRtcDcEvent){.kind              = kind,
                                 .channel_id        = ch->id,
                                 .stream            = ch->stream,
                                 .state             = ch->state,
                                 .previous          = previous,
                                 .stream_generation = ch->generation,
                                 .error             = error};
  dcAppend(&mgr->events, event);
  ++ch->pending_notices;
}

static void dcOpen(DcManager *mgr, DcChannel *ch) {
  ch->state  = xRtcDcState_Open;
  ch->opened = true;
  dcChanged(mgr, ch);
  if (ch->incoming)
    dcNotice(mgr, ch, xRtcDcEventKind_IncomingChannel, xRtcDcState_Connecting, xErrno_Ok);
  dcNotice(mgr, ch, xRtcDcEventKind_ChannelOpen, xRtcDcState_Connecting, xErrno_Ok);
  if (ch->early.first) {
    mgr->events.last->next = ch->early.first;
    mgr->events.last       = ch->early.last;
    ch->early              = (DcEvents){0};
  }
}

static void dcDequeueMessage(DcManager *mgr, DcEvent *node) {
  --node->channel->received;
  --mgr->backlog.messages;
  mgr->backlog.bytes -= node->value.size ? node->value.size : 1;
}

static void dcDiscardEvents(DcManager *mgr, DcEvents *events) {
  while (events->first) {
    DcEvent *node = events->first;
    events->first = node->next;
    if (node->value.kind == xRtcDcEventKind_Message) {
      dcDequeueMessage(mgr, node);
      free(node);
    }
  }
  events->last = NULL;
}

static void dcDiscardSends(DcManager *mgr, DcChannel *ch) {
  while (ch->first) {
    DcSend *node = ch->first;
    ch->first    = node->next;
    free(node);
  }
  mgr->buffered -= ch->queued_bytes;
  ch->last         = NULL;
  ch->queued_bytes = 0;
  ch->queued_count = 0;
  ch->control_size = 0;
}

static void dcFinish(DcManager *mgr, DcChannel *ch, xErrno error, bool reset) {
  if (!xListEmpty(&ch->update)) xListDel(&ch->update);
  if (mgr->write.channel == ch) mgr->write = (DcOperation){0};
  if (mgr->reset.channel == ch) mgr->reset = (DcOperation){0};
  if (ch->has_stream) {
    DcStream *slot = dcStream(mgr, ch->stream);
    slot->channel  = NULL;
    slot->blocked  = error && (ch->incoming || !ch->control_size);
  }
  dcDiscardSends(mgr, ch);
  dcDiscardEvents(mgr, &ch->early);
  --mgr->active;
  xRtcDcState previous = ch->state;
  ch->state            = error ? xRtcDcState_Failed : xRtcDcState_Closed;
  if (error) dcNotice(mgr, ch, xRtcDcEventKind_Failed, previous, error);
  dcNotice(mgr, ch, xRtcDcEventKind_ChannelClose, previous, error);
  if (reset) dcNotice(mgr, ch, xRtcDcEventKind_ResetComplete, previous, xErrno_Ok);
}

xErrno xRtcDcCreate(const xRtcDcConfig *config, xRtcDcManager *out) {
  if (!out) return xErrno_InvalidArg;
  *out             = NULL;
  xRtcDcConfig cfg = config ? *config : (xRtcDcConfig){0};
  if (!cfg.max_channels) cfg.max_channels = 64;
  if (!cfg.max_receive_queue) cfg.max_receive_queue = 64;
  if (!cfg.max_send_queue) cfg.max_send_queue = 64;
  if (!cfg.max_message_size) cfg.max_message_size = 262144;
  if (!cfg.max_buffered_bytes) cfg.max_buffered_bytes = 1048576;
  if (!cfg.max_streams) cfg.max_streams = UINT16_MAX;
  if (cfg.max_channels > DC_MAX_CHANNELS || cfg.max_receive_queue > DC_MAX_QUEUE ||
      cfg.max_send_queue > DC_MAX_QUEUE || cfg.max_message_size > DC_MAX_MESSAGE ||
      cfg.max_buffered_bytes > SIZE_MAX || cfg.max_streams > UINT16_MAX)
    return xErrno_InvalidArg;
  DcManager *mgr = calloc(1, sizeof(*mgr));
  if (!mgr) return xErrno_NoMemory;
  mgr->by_id = xMapCreate(xMapType_Hash, 16, xMapIntHash, xMapIntEq);
  if (!mgr->by_id) {
    free(mgr);
    return xErrno_NoMemory;
  }
  xListInit(&mgr->updates);
  mgr->config = cfg;
  *out        = mgr;
  return xErrno_Ok;
}

size_t xRtcDcActiveCount(xRtcDcManager handle) {
  const DcManager *mgr = handle;
  return mgr ? mgr->active : 0;
}

xErrno xRtcDcFailStream(xRtcDcManager handle, uint16_t stream, uint32_t generation, xErrno cause) {
  DcManager *mgr = handle;
  if (!mgr || !cause || stream >= mgr->config.max_streams) return xErrno_InvalidArg;
  DcStream *slot = dcStream(mgr, stream);
  if (!slot) return xErrno_NoMemory;
  if (slot->generation != generation) return xErrno_NotFound;
  if (slot->channel) dcFinish(mgr, slot->channel, cause, false);
  slot->blocked = true;
  return xErrno_Ok;
}

xErrno xRtcDcCreateChannel(xRtcDcManager handle, const xRtcDcChannelOptions *options,
                           uint64_t *channel_id) {
  DcManager *mgr = handle;
  if (!mgr || !options || !channel_id) return xErrno_InvalidArg;
  *channel_id = 0;
  if (mgr->closed) return xErrno_InvalidState;
  DcChannel *ch = calloc(1, sizeof(*ch));
  if (!ch) return xErrno_NoMemory;
  ch->options = *options;
  xErrno err  = rtcDcepEncodeOpen(options, ch->control, sizeof(ch->control), &ch->control_size);
  if (!err) err = dcRegister(mgr, ch);
  if (err) {
    free(ch);
    return err;
  }
  *channel_id = ch->id;
  return xErrno_Ok;
}

xErrno xRtcDcChannelOptionsOf(xRtcDcManager handle, uint64_t channel_id,
                              xRtcDcChannelOptions *out) {
  if (!handle || !channel_id || !out) return xErrno_InvalidArg;
  DcChannel *ch = dcFind(handle, channel_id);
  if (!ch) return xErrno_NotFound;
  *out = ch->options;
  return xErrno_Ok;
}

xErrno xRtcDcChannelState(xRtcDcManager handle, uint64_t channel_id, xRtcDcState *state,
                          uint16_t *stream, bool *has_stream) {
  if (!handle || !channel_id || !state || !stream || !has_stream) return xErrno_InvalidArg;
  DcChannel *ch = dcFind(handle, channel_id);
  if (!ch) return xErrno_NotFound;
  *state      = ch->state;
  *has_stream = ch->has_stream;
  *stream     = ch->stream;
  return xErrno_Ok;
}

xErrno xRtcDcGetBuffered(xRtcDcManager handle, uint64_t channel_id, size_t *bytes,
                         size_t *messages) {
  if (!handle || !channel_id || !bytes || !messages) return xErrno_InvalidArg;
  DcChannel *ch = dcFind(handle, channel_id);
  if (!ch) return xErrno_NotFound;
  *bytes    = ch->queued_bytes + ch->outstanding;
  *messages = ch->queued_count;
  return xErrno_Ok;
}

static xErrno dcReady(DcManager *mgr, const xRtcDcInput *input) {
  if (mgr->ready) return xErrno_InvalidState;
  if ((input->role != xRtcDcRole_Client && input->role != xRtcDcRole_Server) ||
      input->max_streams > UINT16_MAX)
    return xErrno_InvalidArg;
  mgr->role = input->role;
  if (input->max_streams && input->max_streams < mgr->config.max_streams)
    mgr->config.max_streams = input->max_streams;
  mgr->ready = true;
  for (DcChannel *ch = mgr->channels; ch; ch = ch->next) {
    if (ch->state != xRtcDcState_Connecting) continue;
    xErrno err = dcAssign(mgr, ch);
    if (err) dcFinish(mgr, ch, err == xErrno_Again ? xErrno_Busy : err, false);
  }
  return xErrno_Ok;
}

static xErrno dcControl(DcManager *mgr, DcStream *slot, const xRtcDcInput *input) {
  DcChannel *ch = slot->channel;
  if (rtcDcepIsAck(input->data, input->size)) {
    if (ch && !ch->incoming && !ch->control_size && ch->state == xRtcDcState_Connecting)
      dcOpen(mgr, ch);
    return xErrno_Ok;
  }

  // An OPEN creates a new peer-owned stream. An existing channel, including
  // one draining toward reset, must never be replaced by a duplicate OPEN.
  if (ch || slot->blocked || dcLocal(mgr, input->stream)) return xErrno_Ok;
  xRtcDcChannelOptions options;
  xErrno               err = rtcDcepDecodeOpen(input->data, input->size, &options);
  if (err) return err;
  ch = calloc(1, sizeof(*ch));
  if (!ch) return xErrno_NoMemory;
  ch->options  = options;
  ch->incoming = true;
  rtcDcepEncodeAck(ch->control);
  ch->control_size = 1;
  err              = dcRegister(mgr, ch);
  if (err) {
    free(ch);
    return err;
  }
  dcBind(mgr, ch, input->stream, slot);
  return xErrno_Ok;
}

static xErrno dcReceive(DcManager *mgr, DcChannel *ch, const xRtcDcInput *input) {
  if (!ch || (!ch->incoming && ch->control_size)) return xErrno_Ok;
  if (ch->state == xRtcDcState_Closing && !ch->opened) return xErrno_Ok;
  bool empty = input->ppid == XRTC_DC_PPID_STRING_EMPTY || input->ppid == XRTC_DC_PPID_BINARY_EMPTY;
  bool text  = input->ppid == XRTC_DC_PPID_STRING_EMPTY || input->ppid == XRTC_DC_PPID_STRING;
  if ((!empty && !text && input->ppid != XRTC_DC_PPID_BINARY) || (empty && input->size != 1) ||
      input->size > mgr->config.max_message_size)
    return xErrno_InvalidArg;
  if (ch->received >= mgr->config.max_receive_queue) return xErrno_Again;
  size_t size = empty ? 0 : input->size;
  if (text && !rtcDcValidUtf8(input->data, size)) return xErrno_InvalidArg;

  DcEvent *node = calloc(1, sizeof(*node) + size);
  if (!node) return xErrno_NoMemory;
  if (size) memcpy(node + 1, input->data, size);
  node->channel = ch;
  node->value   = (xRtcDcEvent){.kind              = xRtcDcEventKind_Message,
                                .channel_id        = ch->id,
                                .stream            = ch->stream,
                                .state             = xRtcDcState_Open,
                                .text              = text,
                                .data              = size ? (const uint8_t *)(node + 1) : NULL,
                                .size              = size,
                                .ppid              = input->ppid,
                                .stream_generation = ch->generation};
  ++ch->received;
  ++mgr->backlog.messages;
  mgr->backlog.bytes += input->size;
  dcAppend(ch->state == xRtcDcState_Connecting ? &ch->early : &mgr->events, node);
  return xErrno_Ok;
}

static xErrno dcRelease(DcManager *mgr, const xRtcDcInput *input) {
  // A reset can overtake a final byte release. Keep the retired channel's
  // ledger separate from any new channel already using the stream number.
  for (DcChannel *ch = mgr->channels; ch; ch = ch->next) {
    if (!ch->has_stream || ch->stream != input->stream ||
        ch->generation != input->stream_generation ||
        (input->channel_id && input->channel_id != ch->id))
      continue;
    if (!ch->outstanding) continue;
    if (input->bytes > ch->outstanding) return xErrno_InvalidArg;
    ch->outstanding -= (size_t)input->bytes;
    mgr->buffered -= input->bytes;
    if (!dcTerminal(ch)) dcChanged(mgr, ch);
    break;
  }
  return xErrno_Ok;
}

xErrno xRtcDcHandleInput(xRtcDcManager handle, uint64_t now_ns, const xRtcDcInput *input) {
  DcManager *mgr = handle;
  if (!mgr || !input || now_ns < mgr->now) return xErrno_InvalidArg;
  if (mgr->closed) return xErrno_InvalidState;
  if (mgr->write.id) return xErrno_Busy;
  mgr->now = now_ns;
  if (input->kind == xRtcDcInputKind_Ready) return dcReady(mgr, input);
  if (!mgr->ready) return xErrno_InvalidState;
  if (input->kind == xRtcDcInputKind_Writable) {
    mgr->write.blocked = false;
    mgr->reset.blocked = false;
    return xErrno_Ok;
  }
  if (input->stream >= mgr->config.max_streams) return xErrno_InvalidArg;
  if (input->kind == xRtcDcInputKind_Released) return dcRelease(mgr, input);
  if (input->kind != xRtcDcInputKind_StreamReset && input->kind != xRtcDcInputKind_Data)
    return xErrno_InvalidArg;
  DcStream *slot = dcStream(mgr, input->stream);
  if (!slot) return xErrno_NoMemory;
  DcChannel *ch = slot->channel;
  if (slot->generation != input->stream_generation ||
      (input->channel_id && (!ch || ch->id != input->channel_id)))
    return xErrno_Ok;
  if (input->kind == xRtcDcInputKind_StreamReset) {
    if (ch) dcFinish(mgr, ch, xErrno_Ok, true);
    slot->blocked = false;
    ++slot->generation;
    return xErrno_Ok;
  }
  if (!input->data || !input->size) return xErrno_InvalidArg;
  if (input->ppid == XRTC_DC_PPID_DCEP) return dcControl(mgr, slot, input);
  return dcReceive(mgr, ch, input);
}

static xErrno dcSendResult(xRtcDcSendResult *result, xRtcDcSendStatus status, xErrno error) {
  if (result) {
    result->status = status;
    result->error  = error;
  }
  return error;
}

static xErrno dcCheckWrite(const DcManager *mgr, const DcChannel *ch, size_t size,
                           xRtcDcSendResult *result) {
  if (!ch) return dcSendResult(result, xRtcDcSendStatus_Invalid, xErrno_NotFound);
  if (ch->state == xRtcDcState_Closing || dcTerminal(ch))
    return dcSendResult(result, xRtcDcSendStatus_Closed, xErrno_InvalidState);
  if (size > mgr->config.max_message_size || size > mgr->config.max_buffered_bytes)
    return dcSendResult(result, xRtcDcSendStatus_TooLarge, xErrno_InvalidArg);
  if (ch->state != xRtcDcState_Open || ch->queued_count >= mgr->config.max_send_queue ||
      size > mgr->config.max_buffered_bytes - mgr->buffered)
    return dcSendResult(result, xRtcDcSendStatus_Again, xErrno_Again);
  return xErrno_Ok;
}

xErrno xRtcDcCanWrite(xRtcDcManager handle, uint64_t channel_id, size_t size) {
  if (!handle || !channel_id) return xErrno_InvalidArg;
  return dcCheckWrite(handle, dcFind(handle, channel_id), size, NULL);
}

static bool dcPolicyMatches(const xRtcDcAppSend *send, const xRtcDcChannelOptions *options) {
  if (!send->ordered && !send->reliability && !send->max_retransmits && !send->max_lifetime_ms)
    return true;
  if (send->ordered != options->ordered || send->reliability != options->reliability.mode)
    return false;
  if (send->reliability == xRtcDcReliability_MaxRetransmits)
    return send->max_retransmits == options->reliability.value;
  if (send->reliability == xRtcDcReliability_MaxLifetimeMs)
    return send->max_lifetime_ms == options->reliability.value;
  return true;
}

xErrno xRtcDcHandleWrite(xRtcDcManager handle, uint64_t now_ns, const xRtcDcAppSend *send,
                         xRtcDcSendResult *result) {
  DcManager *mgr = handle;
  if (!result) return xErrno_InvalidArg;
  *result = (xRtcDcSendResult){0};
  if (!mgr || !send || !send->channel_id || (send->size && !send->data) || now_ns < mgr->now)
    return dcSendResult(result, xRtcDcSendStatus_Invalid, xErrno_InvalidArg);
  mgr->now       = now_ns;
  DcChannel *ch  = dcFind(mgr, send->channel_id);
  xErrno     err = dcCheckWrite(mgr, ch, send->size, result);
  if (err) return err;
  if (!dcPolicyMatches(send, &ch->options) ||
      (send->text && !rtcDcValidUtf8(send->data, send->size)))
    return dcSendResult(result, xRtcDcSendStatus_Invalid, xErrno_InvalidArg);

  DcSend *node = malloc(sizeof(*node) + (send->size ? send->size : 1));
  if (!node) return dcSendResult(result, xRtcDcSendStatus_Invalid, xErrno_NoMemory);
  node->next        = NULL;
  node->sequence    = ++mgr->next_sequence;
  node->accepted_ns = now_ns;
  node->size        = send->size;
  if (send->size) {
    node->ppid = send->text ? XRTC_DC_PPID_STRING : XRTC_DC_PPID_BINARY;
    memcpy(node->data, send->data, send->size);
  } else {
    node->ppid    = send->text ? XRTC_DC_PPID_STRING_EMPTY : XRTC_DC_PPID_BINARY_EMPTY;
    node->data[0] = 0;
  }
  if (ch->last)
    ch->last->next = node;
  else
    ch->first = node;
  ch->last = node;
  ++ch->queued_count;
  ch->queued_bytes += send->size;
  mgr->buffered += send->size;
  dcChanged(mgr, ch);
  result->ppid = node->ppid;
  return dcSendResult(result, xRtcDcSendStatus_Ok, xErrno_Ok);
}

static DcChannel *dcNextOutgoing(DcManager *mgr) {
  DcChannel *oldest = NULL;
  for (DcChannel *ch = mgr->channels; ch; ch = ch->next) {
    if (ch->control_size) return ch;
    if (ch->first && (!oldest || ch->first->sequence < oldest->first->sequence)) oldest = ch;
  }
  return oldest;
}

xErrno xRtcDcPollOutgoing(xRtcDcManager handle, uint64_t now_ns, xRtcDcOutgoing *out) {
  DcManager *mgr = handle;
  if (!mgr || !out || now_ns < mgr->now) return xErrno_InvalidArg;
  mgr->now = now_ns;
  if (!mgr->ready || mgr->write.id || mgr->write.blocked || mgr->closed) return xErrno_Again;
  DcChannel *ch = mgr->write.channel ? mgr->write.channel : dcNextOutgoing(mgr);
  if (!ch) return xErrno_Again;
  mgr->write.channel = ch;
  mgr->write.id      = ++mgr->next_operation;
  *out               = (xRtcDcOutgoing){.id                = mgr->write.id,
                                        .channel_id        = ch->id,
                                        .stream            = ch->stream,
                                        .stream_generation = ch->generation};
  if (ch->control_size) {
    out->ppid        = XRTC_DC_PPID_DCEP;
    out->ordered     = true;
    out->reliability = xRtcDcReliability_Reliable;
    out->data        = ch->control;
    out->size        = ch->control_size;
  } else {
    DcSend *node     = ch->first;
    out->ppid        = node->ppid;
    out->ordered     = ch->options.ordered;
    out->reliability = ch->options.reliability.mode;
    if (out->reliability == xRtcDcReliability_MaxRetransmits)
      out->max_retransmits = ch->options.reliability.value;
    if (out->reliability == xRtcDcReliability_MaxLifetimeMs) {
      uint64_t elapsed_ms = (now_ns - node->accepted_ns) / UINT64_C(1000000);
      uint32_t limit      = ch->options.reliability.value;
      out->max_lifetime   = elapsed_ms >= limit ? 0 : limit - (uint32_t)elapsed_ms;
    }
    out->data = node->data;
    out->size = node->size ? node->size : 1;
  }
  return xErrno_Ok;
}

xErrno xRtcDcHandleWriteResult(xRtcDcManager handle, uint64_t now_ns, uint64_t id, xErrno result) {
  DcManager *mgr = handle;
  if (!mgr || !id || now_ns < mgr->now) return xErrno_InvalidArg;
  if (id != mgr->write.id) return xErrno_NotFound;
  mgr->now           = now_ns;
  DcChannel *ch      = mgr->write.channel;
  mgr->write.id      = 0;
  mgr->write.blocked = result == xErrno_Again;
  if (mgr->write.blocked) return xErrno_Ok;
  mgr->write.channel = NULL;
  if (ch->control_size) {
    if (result) {
      dcFinish(mgr, ch, result, false);
    } else {
      ch->control_size = 0;
      if (ch->incoming && ch->state == xRtcDcState_Connecting) dcOpen(mgr, ch);
    }
    return xErrno_Ok;
  }

  DcSend *node = ch->first;
  ch->first    = node->next;
  if (!ch->first) ch->last = NULL;
  --ch->queued_count;
  ch->queued_bytes -= node->size;
  if (result == xErrno_Ok)
    ch->outstanding += node->size;
  else
    mgr->buffered -= node->size;
  free(node);
  if (result) dcFinish(mgr, ch, result, false);
  return xErrno_Ok;
}

xErrno xRtcDcCloseChannel(xRtcDcManager handle, uint64_t channel_id) {
  DcManager *mgr = handle;
  if (!mgr || !channel_id) return xErrno_InvalidArg;
  DcChannel *ch = dcFind(mgr, channel_id);
  if (!ch) return channel_id <= mgr->next_channel ? xErrno_Ok : xErrno_NotFound;
  if (dcTerminal(ch) || ch->state == xRtcDcState_Closing) return xErrno_Ok;
  if (mgr->write.channel == ch && mgr->write.id) return xErrno_Busy;
  // A locally created stream never submitted to SCTP needs no reset.
  if (!ch->has_stream || (!ch->incoming && ch->control_size))
    dcFinish(mgr, ch, xErrno_Ok, false);
  else {
    ch->state = xRtcDcState_Closing;
    dcChanged(mgr, ch);
  }
  return xErrno_Ok;
}

static DcChannel *dcNextReset(DcManager *mgr) {
  // SCTP drains accepted data. Submit all queued tail messages first.
  for (DcChannel *ch = mgr->channels; ch; ch = ch->next) {
    if (ch->state == xRtcDcState_Closing && !ch->reset_accepted && !ch->first && !ch->control_size)
      return ch;
  }
  return NULL;
}

xErrno xRtcDcPollReset(xRtcDcManager handle, xRtcDcResetRequest *out) {
  DcManager *mgr = handle;
  if (!mgr || !out) return xErrno_InvalidArg;
  if (mgr->reset.id || mgr->reset.blocked || mgr->closed) return xErrno_Again;
  DcChannel *ch = mgr->reset.channel ? mgr->reset.channel : dcNextReset(mgr);
  if (!ch) return xErrno_Again;
  mgr->reset.channel = ch;
  mgr->reset.id      = ++mgr->next_operation;
  *out               = (xRtcDcResetRequest){.id                = mgr->reset.id,
                                            .stream            = ch->stream,
                                            .stream_generation = ch->generation,
                                            .bidirectional     = true};
  return xErrno_Ok;
}

xErrno xRtcDcHandleResetResult(xRtcDcManager handle, uint64_t id, xErrno result) {
  DcManager *mgr = handle;
  if (!mgr || !id) return xErrno_InvalidArg;
  if (mgr->reset.id != id) return xErrno_NotFound;
  DcChannel *ch      = mgr->reset.channel;
  mgr->reset.id      = 0;
  mgr->reset.blocked = result == xErrno_Again;
  if (mgr->reset.blocked) return xErrno_Ok;
  mgr->reset.channel = NULL;
  if (result == xErrno_Ok)
    ch->reset_accepted = true;
  else
    dcFinish(mgr, ch, result, false);
  return xErrno_Ok;
}

xErrno xRtcDcPollEvent(xRtcDcManager handle, xRtcDcEvent *out) {
  DcManager *mgr = handle;
  if (!mgr || !out) return xErrno_InvalidArg;
  DcEvent *node = mgr->events.first;
  if (!node) return xErrno_Again;
  mgr->events.first = node->next;
  if (!mgr->events.first) mgr->events.last = NULL;
  *out = node->value;
  if (out->kind == xRtcDcEventKind_Message) {
    dcDequeueMessage(mgr, node);
    if (!dcTerminal(node->channel)) {
      node->channel->readable = true;
      dcChanged(mgr, node->channel);
    }
    if (!out->size) free(node);
  } else {
    --node->channel->pending_notices;
  }
  return xErrno_Ok;
}

xRtcDcBacklog xRtcDcGetBacklog(xRtcDcManager handle) {
  const DcManager *mgr = handle;
  return mgr->backlog;
}

xErrno xRtcDcPollUpdate(xRtcDcManager handle, xRtcDcUpdate *out) {
  DcManager *mgr = handle;
  if (!mgr || !out) return xErrno_InvalidArg;
  if (xListEmpty(&mgr->updates)) return xErrno_Again;
  DcChannel *ch = xContainerOf(mgr->updates.next, DcChannel, update);
  xListDel(&ch->update);
  xListInit(&ch->update);
  *out         = (xRtcDcUpdate){.channel_id     = ch->id,
                                .state          = ch->state,
                                .has_stream     = ch->has_stream,
                                .stream         = ch->stream,
                                .buffered_bytes = ch->queued_bytes + ch->outstanding,
                                .readable       = ch->readable};
  ch->readable = false;
  return xErrno_Ok;
}

void xRtcDcMessageRelease(xRtcDcManager handle, const uint8_t *data) {
  (void)handle;
  // The payload follows its detached event header in a single allocation.
  if (data) free((DcEvent *)data - 1);
}

xErrno xRtcDcClose(xRtcDcManager handle, xErrno cause) {
  DcManager *mgr = handle;
  if (!mgr) return xErrno_InvalidArg;
  if (mgr->closed) return xErrno_Ok;
  if (mgr->write.id) return xErrno_Busy;
  mgr->closed = true;
  for (DcChannel *ch = mgr->channels; ch; ch = ch->next) {
    if (!dcTerminal(ch)) dcFinish(mgr, ch, cause, false);
    ch->outstanding = 0;
  }
  mgr->buffered = 0;
  return xErrno_Ok;
}

void xRtcDcDestroy(xRtcDcManager handle) {
  DcManager *mgr = handle;
  if (!mgr) return;
  xMapDestroy(mgr->by_id);
  dcDiscardEvents(mgr, &mgr->events);
  while (mgr->channels) {
    DcChannel *ch = mgr->channels;
    mgr->channels = ch->next;
    dcDiscardEvents(mgr, &ch->early);
    dcDiscardSends(mgr, ch);
    free(ch);
  }
  for (size_t i = 0; i < 256; ++i)
    free(mgr->streams[i]);
  free(mgr);
}
