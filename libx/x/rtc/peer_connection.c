/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "peer_private.h"

#include <stdlib.h>
#include <string.h>

static xErrno validateConfig(xRtcPeerConfig *config) {
  if (config->signaling != xRtcSignalingMode_Trickle &&
      config->signaling != xRtcSignalingMode_Complete)
    return xErrno_InvalidArg;
  if (!config->ice.max_datagram_size) config->ice.max_datagram_size = XRTC_DTLS_MTU_DEFAULT;
  // The remote SCTP packetizer can have a larger path MTU than our sender.
  if (!config->ice.max_receive_size) config->ice.max_receive_size = XRTC_DTLS_PACKET_MAX;
  if (!config->sctp_port) config->sctp_port = XRTC_SDP_SCTP_PORT_DEFAULT;
  if (!config->max_channels) config->max_channels = 64;
  if (!config->max_message_size) config->max_message_size = 262144;
  if (!config->max_buffered_bytes) config->max_buffered_bytes = 1048576;
  if (!config->max_queued_messages) config->max_queued_messages = 64;
  if (!config->max_incoming_bytes) config->max_incoming_bytes = 1048576;
  if (!config->max_incoming_messages) config->max_incoming_messages = 128;
  if (config->ice.max_datagram_size < 576 || config->ice.max_datagram_size > XRTC_DTLS_PACKET_MAX ||
      config->ice.max_receive_size > XRTC_DTLS_PACKET_MAX ||
      config->max_channels > XRTC_SCTP_MAX_STREAMS)
    return xErrno_InvalidArg;
  return xErrno_Ok;
}

xErrno peerCreateChannels(const xRtcPeerConfig *cfg, xRtcDcManager *out) {
  xRtcDcConfig dc = {.max_channels       = cfg->max_channels,
                     .max_receive_queue  = cfg->max_incoming_messages,
                     .max_send_queue     = cfg->max_queued_messages,
                     .max_message_size   = cfg->max_message_size,
                     .max_buffered_bytes = cfg->max_buffered_bytes};
  return xRtcDcCreate(&dc, out);
}

xErrno xRtcPeerCreate(const xRtcPeerConfig *config, xRtcPeerConnection *out) {
  if (!out) return xErrno_InvalidArg;
  *out                    = NULL;
  xRtcPeerConfig settings = {0};
  if (config) settings = *config;
  xErrno err = validateConfig(&settings);
  if (err) return err;
  RtcPeer *peer = calloc(1, sizeof(*peer));
  if (!peer) return xErrno_NoMemory;
  xListInit(&peer->inbox.ready);
  xListInit(&peer->inbox.backlog);
  peer->config              = settings;
  peer->stats.state.version = 1;
  peer->stats.max_send_size = settings.max_message_size;
  err                       = xRtcIceCreate(&settings.ice, &peer->ice);
  if (!err) err = peerCreateChannels(&settings, &peer->association.channels);
  if (err) {
    xRtcPeerDestroy(peer);
    return err;
  }
  *out = peer;
  return xErrno_Ok;
}

xErrno xRtcPeerSetPortStrategy(xRtcPeerConnection handle, const xRtcIcePortStrategy *strategy) {
  RtcPeer *peer = handle;
  if (!peer || !strategy) return xErrno_InvalidArg;
  if (peer->closing) return xErrno_InvalidState;
  return xRtcIceSetPortStrategy(peer->ice, strategy);
}

xErrno xRtcPeerSetBirthdayLimit(xRtcPeerConnection handle, uint32_t limit) {
  RtcPeer *peer = handle;
  if (!peer) return xErrno_InvalidArg;
  if (peer->closing) return xErrno_InvalidState;
  return xRtcIceSetBirthdayLimit(peer->ice, limit);
}

void peerChanged(RtcPeer *peer) {
  peer->stats.state.negotiation_needed = peerNeedsNegotiation(peer);
  ++peer->stats.state.version;
  peer->state_pending = true;
}

void peerWritable(RtcPeer *peer) {
  peer->writable_pending = true;
}

xErrno peerEmit(RtcPeer *peer, const xRtcPeerEvent *event) {
  if (peer->event_count >= RTC_EVENT_LIMIT && event->kind != xRtcPeerEventKind_Release)
    return xErrno_Busy;
  PeerEvent *item = malloc(sizeof(*item));
  if (!item) return xErrno_NoMemory;
  item->value = *event;
  item->next  = NULL;
  if (peer->last_event)
    peer->last_event->next = item;
  else
    peer->events = item;
  peer->last_event = item;
  ++peer->event_count;
  return xErrno_Ok;
}

xErrno peerEnter(RtcPeer *peer, uint64_t now) {
  if (!peer || now < peer->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->closing) return xErrno_InvalidState;
  peer->now = now;
  return peerTick(peer);
}

xErrno peerFail(RtcPeer *peer, xRtcStage stage, xErrno error) {
  if (!peer->closing) {
    xRtcPeerState *state   = &peer->stats.state;
    state->failed_stage    = stage;
    state->error           = error;
    state->connection      = xRtcConnectionState_Failed;
    state->signaling       = xRtcSignalingState_Closed;
    state->has_path        = false;
    peer->closing          = true;
    peer->more             = false;
    peer->writable_pending = false;
    xRtcIceGetStats(peer->ice, &peer->stats.ice);
    peerCloseChannels(peer, stage, error);
    xRtcIceClose(peer->ice);
    peer->ice_closed = true;
    peerChanged(peer);
  }
  return error;
}

void xRtcSignalRelease(xRtcSignal *signal) {
  if (!signal) return;
  free((void *)signal->data);
  *signal = (xRtcSignal){0};
}

void xRtcPeerEventRelease(xRtcPeerEvent *event) {
  if (!event) return;
  if (event->kind == xRtcPeerEventKind_Signal) xRtcSignalRelease(&event->signal);
  *event = (xRtcPeerEvent){0};
}

xErrno xRtcPeerPollEvent(xRtcPeerConnection handle, xRtcPeerEvent *out) {
  RtcPeer *peer = handle;
  if (!peer || !out) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->ice_closed) {
    xErrno err = peerDrainIce(peer);
    if (err && !peer->events && !peer->state_pending) return err;
  }
  while (peer->events) {
    PeerEvent *item = peer->events;
    *out            = item->value;
    peer->events    = item->next;
    if (!peer->events) peer->last_event = NULL;
    --peer->event_count;
    free(item);
    if (out->kind == xRtcPeerEventKind_BindBirthday &&
        (peer->closing || peer->stats.state.ice != xRtcIceState_Checking ||
         out->generation != peer->stats.state.generation))
      continue;
    return xErrno_Ok;
  }
  if (peer->state_pending) {
    peer->state_pending = false;
    *out                = (xRtcPeerEvent){.kind         = xRtcPeerEventKind_State,
                                          .generation   = peer->stats.state.generation,
                                          .error        = peer->stats.state.error,
                                          .failed_stage = peer->stats.state.failed_stage};
  } else if (peer->writable_pending) {
    peer->writable_pending = false;
    *out                   = (xRtcPeerEvent){.kind       = xRtcPeerEventKind_Writable,
                                             .generation = peer->stats.state.generation};
  } else {
    xRtcDcUpdate change;
    xErrno       err = xRtcDcPollUpdate(peer->association.channels, &change);
    if (err) return err;
    *out = (xRtcPeerEvent){.kind       = xRtcPeerEventKind_ChannelUpdate,
                           .generation = peer->stats.state.path.generation,
                           .channel_id = peerId(peer, change.channel_id),
                           .update     = {.state          = change.state,
                                          .has_stream     = change.has_stream,
                                          .stream         = change.stream,
                                          .buffered_bytes = change.buffered_bytes,
                                          .readable       = change.readable}};
  }
  return xErrno_Ok;
}

xErrno xRtcPeerCreateDataChannel(xRtcPeerConnection handle, const xRtcChannelOptions *options,
                                 xRtcChannelId *out) {
  RtcPeer *peer = handle;
  if (!peer || !options || !out || !memchr(options->label, 0, sizeof(options->label)) ||
      !memchr(options->protocol, 0, sizeof(options->protocol)) ||
      options->reliability < xRtcReliability_Reliable ||
      options->reliability > xRtcReliability_MaxLifetimeMs)
    return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->closing) return xErrno_InvalidState;
  xRtcDcChannelOptions native = {.ordered     = !options->unordered,
                                 .reliability = {options->reliability, options->reliability_value}};
  memcpy(native.label, options->label, sizeof(native.label));
  memcpy(native.protocol, options->protocol, sizeof(native.protocol));
  uint64_t id;
  xErrno   err = xRtcDcCreateChannel(peer->association.channels, &native, &id);
  if (err) return err;
  *out = peerId(peer, id);
  peerChannelsChanged(peer);
  return peerDrive(peer);
}

xErrno xRtcPeerGetChannel(xRtcPeerConnection handle, xRtcChannelId id, xRtcChannelInfo *out) {
  RtcPeer *peer = handle;
  if (!peer || !out || !id) return xErrno_InvalidArg;
  uint32_t             native_id = (uint32_t)id;
  xRtcDcChannelOptions options;
  xErrno               err = peerOwnsChannel(peer, id)
                               ? xRtcDcChannelOptionsOf(peer->association.channels, native_id, &options)
                               : xErrno_NotFound;
  if (err == xErrno_NotFound) {
    // A legacy consumer can query an earlier IncomingChannel or ChannelOpen
    // after the manager has reclaimed the stream. Its terminal notice owns
    // the metadata until the consumer observes that notice.
    for (const PeerEvent *item = peer->events; item; item = item->next) {
      const xRtcPeerEvent *event = &item->value;
      if (event->kind != xRtcPeerEventKind_ChannelClosed || event->channel_id != id) continue;
      *out =
        (xRtcChannelInfo){.id      = id,
                          .options = event->channel.options,
                          .state = event->error ? xRtcChannelState_Failed : xRtcChannelState_Closed,
                          .has_stream = event->channel.has_stream,
                          .stream     = event->channel.stream};
      return xErrno_Ok;
    }
  }
  if (err) return err;
  *out                           = (xRtcChannelInfo){.id = id};
  out->options.unordered         = !options.ordered;
  out->options.reliability       = options.reliability.mode;
  out->options.reliability_value = options.reliability.value;
  memcpy(out->options.label, options.label, sizeof(options.label));
  memcpy(out->options.protocol, options.protocol, sizeof(options.protocol));
  err = xRtcDcChannelState(peer->association.channels, native_id, &out->state, &out->stream,
                           &out->has_stream);
  if (err) return err;
  if (peer->closing && out->state < xRtcChannelState_Closing) out->state = xRtcChannelState_Closing;
  return xRtcDcGetBuffered(peer->association.channels, native_id, &out->buffered_bytes,
                           &out->queued_messages);
}

xErrno xRtcPeerCloseChannel(xRtcPeerConnection handle, xRtcChannelId id) {
  RtcPeer *peer = handle;
  if (!peer || !id) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->closing) return xErrno_Ok;
  if (!peerOwnsChannel(peer, id)) return xErrno_NotFound;
  xErrno err = xRtcDcCloseChannel(peer->association.channels, (uint32_t)id);
  if (err) return err;
  peerChannelsChanged(peer);
  return peerDrive(peer);
}

xErrno xRtcPeerCanWrite(xRtcPeerConnection handle, xRtcChannelId id, size_t size) {
  RtcPeer *peer = handle;
  if (!peer || !id || size > peer->stats.max_send_size || size > peer->config.max_buffered_bytes)
    return xErrno_InvalidArg;
  if (peer->closing) return xErrno_InvalidState;
  if (!peerOwnsChannel(peer, id)) return xErrno_NotFound;
  xErrno err = xRtcDcCanWrite(peer->association.channels, (uint32_t)id, size);
  if (err) return err;
  return peer->association.connected && peer->stats.state.has_path ? xErrno_Ok : xErrno_Again;
}

xErrno xRtcPeerHandleWrite(xRtcPeerConnection handle, uint64_t now, const xRtcMessage *msg) {
  RtcPeer *peer = handle;
  if (!msg || (msg->size && !msg->data)) return xErrno_InvalidArg;
  xErrno err = peerEnter(peer, now);
  if (err) return err;
  err = xRtcPeerCanWrite(peer, msg->channel_id, msg->size);
  if (err) return err;
  xRtcDcAppSend    send = {.channel_id = (uint32_t)msg->channel_id,
                           .text       = msg->text,
                           .data       = msg->data,
                           .size       = msg->size};
  xRtcDcSendResult result;
  err = xRtcDcHandleWrite(peer->association.channels, now, &send, &result);
  if (err) return err;
  ++peer->stats.sent_messages;
  // Submission has committed. A downstream failure is a terminal state
  // notification, never an invitation to submit this message twice.
  peerDrive(peer);
  return xErrno_Ok;
}

xErrno xRtcPeerHandleEvent(xRtcPeerConnection handle, uint64_t now, const xRtcIceInput *input) {
  RtcPeer *peer = handle;
  if (!input) return xErrno_InvalidArg;
  if (peer && peer->closing &&
      (input->kind == xRtcIceInputKind_Writable ||
       input->kind == xRtcIceInputKind_EndpointClosed)) {
    if (now < peer->now || now == UINT64_MAX) return xErrno_InvalidArg;
    if (peer->pending_write) return xErrno_Busy;
    peer->now = now;
    return xRtcIceHandleEvent(peer->ice, now, input);
  }
  xErrno err = peerEnter(peer, now);
  if (!err) err = xRtcIceHandleEvent(peer->ice, now, input);
  return err ? err : peerDrive(peer);
}

xErrno xRtcPeerAddRelay(xRtcPeerConnection handle, uint64_t now, const xRtcIceRelay *relay) {
  RtcPeer *peer = handle;
  if (!relay) return xErrno_InvalidArg;
  xErrno err = peerEnter(peer, now);
  if (!err) err = xRtcIceAddRelay(peer->ice, now, relay);
  return err ? err : peerDrive(peer);
}

xErrno xRtcPeerHandleRead(xRtcPeerConnection handle, uint64_t now, uint64_t generation,
                          uint32_t endpoint, const xRtcAddress *source, const uint8_t *data,
                          size_t size) {
  RtcPeer *peer = handle;
  if (!source || (!data && size)) return xErrno_InvalidArg;
  xErrno err = peerEnter(peer, now);
  if (err) return err;
  err = xRtcIceHandleRead(peer->ice, now, generation, endpoint, source, data, size);
  if (err) return err;
  // A ClientHello can race the Answer and nomination. Retain just one
  // datagram and recheck its complete path before giving it to DTLS.
  PeerRound *negotiation =
    peer->signaling.pending ? peer->signaling.pending : peer->signaling.switching;
  if (negotiation && generation == negotiation->generation && !peer->hello && size >= 26 &&
      size <= peer->config.ice.max_receive_size && data[0] == 22 && data[1] == 0xfe &&
      data[13] == 1) {
    peer->hello = malloc(sizeof(*peer->hello));
    if (!peer->hello) return peerFail(peer, xRtcStage_Dtls, xErrno_NoMemory);
    peer->hello->generation = generation;
    peer->hello->endpoint   = endpoint;
    peer->hello->source     = *source;
    peer->hello->size       = size;
    memcpy(peer->hello->data, data, size);
  }
  return peerDrive(peer);
}

xErrno xRtcPeerPollWrite(xRtcPeerConnection handle, uint64_t now, xRtcIceWrite *out) {
  RtcPeer *peer = handle;
  if (!peer || !out || now < peer->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  peer->now  = now;
  xErrno err = peerTick(peer);
  if (err) return err;
  err = xRtcIcePollWrite(peer->ice, now, out);
  if (err == xErrno_Again && peer->closing && !peer->ice_closed) {
    xRtcIceGetStats(peer->ice, &peer->stats.ice);
    // Again also covers an endpoint that still owns a retry. Closing ICE
    // would discard that packet and release the endpoint before Writable.
    if (!peer->stats.ice.write_blocked) {
      peer->stats.state.has_path = false;
      peer->ice_closed           = true;
      err                        = xRtcIceClose(peer->ice);
      if (!err) err = xRtcIcePollWrite(peer->ice, now, out);
    }
  }
  if (err == xErrno_Ok)
    peer->pending_write = out->id;
  else if (err == xErrno_Again) {
    xErrno events = peerDrainIce(peer);
    if (events) return events;
  }
  return err;
}

xErrno xRtcPeerHandleWriteResult(xRtcPeerConnection handle, uint64_t now, uint64_t id,
                                 xErrno result) {
  RtcPeer *peer = handle;
  if (!peer || now < peer->now || now == UINT64_MAX || result == xErrno_Pending)
    return xErrno_InvalidArg;
  if (!id || id != peer->pending_write) return xErrno_NotFound;
  peer->now           = now;
  peer->pending_write = 0;
  xErrno err          = xRtcIceHandleWriteResult(peer->ice, now, id, result);
  if (err) return peerFail(peer, xRtcStage_Ice, err);
  return peerDrive(peer);
}

xErrno xRtcPeerGetState(xRtcPeerConnection handle, xRtcPeerState *out) {
  RtcPeer *peer = handle;
  if (!peer || !out) return xErrno_InvalidArg;
  *out = peer->stats.state;
  return xErrno_Ok;
}

xErrno xRtcPeerGetStats(xRtcPeerConnection handle, xRtcPeerStats *out) {
  RtcPeer *peer = handle;
  if (!peer || !out) return xErrno_InvalidArg;
  *out = peer->stats;
  if (!peer->ice_closed) xRtcIceGetStats(peer->ice, &out->ice);
  if (peer->association.sctp) {
    xRtcSctpStats stats;
    if (!xRtcSctpGetStats(peer->association.sctp, &stats))
      out->sctp_retransmissions += stats.retransmissions;
  }
  return xErrno_Ok;
}

void xRtcPeerDestroy(xRtcPeerConnection handle) {
  RtcPeer *peer = handle;
  if (!peer) return;
  peerStopTransport(peer);
  xRtcIceDestroy(peer->ice);
  peerFreeSignaling(&peer->signaling);
  free(peer->hello);
  while (peer->events) {
    PeerEvent *item = peer->events;
    peer->events    = item->next;
    xRtcPeerEventRelease(&item->value);
    free(item);
  }
  peerFreeInbox(&peer->inbox);
  free(peer);
}
