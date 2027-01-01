/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "peer_private.h"

#include <stdlib.h>
#include <string.h>

static void stopAssociation(RtcPeer *peer) {
  PeerAssociation *association = &peer->association;
  if (association->sctp) {
    xRtcSctpStats stats;
    if (!xRtcSctpGetStats(association->sctp, &stats))
      peer->stats.sctp_retransmissions += stats.retransmissions;
    xRtcSctpDestroy(association->sctp);
  }
  xRtcSctpReadRelease(&association->held);
  xRtcDcDestroy(association->channels);
}

void peerStopTransport(RtcPeer *peer) {
  stopAssociation(peer);
  xRtcIceDatagramRelease(&peer->input);
  xRtcDtlsDestroy(peer->dtls);
  peer->dtls = NULL;
}

static xErrno startAssociation(RtcPeer *peer) {
  if (!peer->authenticated || peer->association.sctp) return xErrno_InvalidState;
  size_t mtu;
  xErrno err = xRtcDtlsMaxPayload(peer->dtls, &mtu);
  if (err) return err;
  // DCEP control frames have their own size limit, independent of the user
  // message budget. They must still fit when the user only sends tiny messages.
  const uint32_t control_size = 12 + XRTC_LABEL_MAX + XRTC_PROTOCOL_MAX;
  xRtcSctpConfig config       = {.local_port          = peer->signaling.active->local.sctp_port,
                                 .remote_port         = peer->signaling.active->remote.sctp_port,
                                 .max_message_size    = peer->config.max_message_size,
                                 .receive_buffer_size = peer->config.max_incoming_bytes,
                                 .send_buffer_size    = peer->config.max_buffered_bytes,
                                 .max_fragments       = UINT16_MAX,
                                 .path_mtu            = (uint32_t)mtu};
  if (config.max_message_size < control_size) config.max_message_size = control_size;
  if (config.send_buffer_size < control_size) config.send_buffer_size = control_size;
  err = xRtcSctpCreate(&config, &peer->association.sctp);
  if (err) return err;
  peerUpdateWindow(peer);
  err = xRtcSctpStart(peer->association.sctp, peer->now, peer->signaling.active->seed);
  if (!err) ++peer->stats.association;
  return err;
}

static xErrno replaceAssociation(RtcPeer *peer) {
  PeerAssociation next = {.epoch = peer->association.epoch + 1};
  xErrno          err  = peerCreateChannels(&peer->config, &next.channels);
  if (err) return err;
  // Transfer acknowledged messages under their old IDs before stream reuse.
  err = peerCloseChannels(peer, xRtcStage_Sctp, xErrno_Cancelled);
  if (err) {
    xRtcDcDestroy(next.channels);
    return err;
  }
  stopAssociation(peer);
  peer->association             = next;
  peer->stats.sctp_connected_ns = 0;
  return xErrno_Ok;
}

static xErrno replayHello(RtcPeer *peer) {
  PeerHello *hello = peer->hello;
  if (!hello) return xErrno_Ok;
  peer->hello               = NULL;
  const xRtcIcePath *path   = &peer->stats.state.path;
  const xRtcAddress *remote = &path->remote.address;
  xErrno             err    = xErrno_Ok;
  if (peer->role == xRtcDtlsRole_Server && path->generation == hello->generation &&
      path->endpoint == hello->endpoint && remote->family == hello->source.family &&
      remote->port == hello->source.port && remote->scope == hello->source.scope &&
      !memcmp(remote->ip, hello->source.ip, remote->family == 4 ? 4 : 16))
    err = xRtcDtlsHandleRead(peer->dtls, peer->now, hello->data, hello->size);
  free(hello);
  return err;
}

xErrno peerStartTransport(RtcPeer *peer, xRtcDtlsRole role, bool reuse_dtls, bool reuse_sctp) {
  const xRtcIcePath *path = &peer->stats.state.path;
  xErrno             err  = xErrno_Ok;
  if (peer->started && !reuse_sctp) {
    err = replaceAssociation(peer);
    if (err) return peerFail(peer, xRtcStage_Channel, err);
  }
  peer->role = role;
  if (!reuse_dtls) {
    xRtcIceDatagramRelease(&peer->input);
    peer->packet_size                 = 0;
    peer->authenticated               = false;
    peer->stats.dtls_authenticated_ns = 0;
    err                               = peer->started ? xRtcDtlsRestart(peer->dtls, peer->now, role)
                                                      : xRtcDtlsSetRole(peer->dtls, role);
    if (err) return peerFail(peer, xRtcStage_Dtls, err);
    xRtcDtlsInput identity = {.kind = xRtcDtlsInputKind_RemoteFingerprints, .fingerprint_count = 1};
    strcpy(identity.fingerprints[0].algorithm, "sha-256");
    memcpy(identity.fingerprints[0].digest, peer->signaling.active->remote.fingerprint.digest,
           XRTC_DTLS_FINGERPRINT_SIZE);
    err = xRtcDtlsHandleEvent(peer->dtls, peer->now, &identity);
    if (err) return peerFail(peer, xRtcStage_Dtls, err);
  }
  xRtcDtlsInput input = {.kind              = xRtcDtlsInputKind_SelectedMtu,
                         .max_datagram_size = path->max_datagram_size,
                         .path_generation   = path->generation};
  err                 = xRtcDtlsHandleEvent(peer->dtls, peer->now, &input);
  if (err) return peerFail(peer, xRtcStage_Dtls, err);
  if (!reuse_dtls) {
    peer->started = true;
    err           = xRtcDtlsStart(peer->dtls, peer->now);
    if (!err) err = replayHello(peer);
    return err ? peerFail(peer, xRtcStage_Dtls, err) : xErrno_Ok;
  }
  free(peer->hello);
  peer->hello = NULL;
  if (!reuse_sctp) {
    err = startAssociation(peer);
  } else if (peer->signaling.active->new_ice) {
    size_t mtu;
    err = xRtcDtlsMaxPayload(peer->dtls, &mtu);
    if (!err) err = xRtcSctpUpdateMtu(peer->association.sctp, peer->now, mtu);
  }
  return err ? peerFail(peer, xRtcStage_Sctp, err) : xErrno_Ok;
}

static xErrno iceEvent(RtcPeer *peer, const xRtcIceEvent *event) {
  xRtcPeerState *state = &peer->stats.state;
  if (peer->closing && event->kind != xRtcIceEventKind_Release) return xErrno_Ok;
  switch (event->kind) {
  case xRtcIceEventKind_BindBirthday:
    return peerEmit(peer, &(xRtcPeerEvent){.kind       = xRtcPeerEventKind_BindBirthday,
                                           .generation = event->generation,
                                           .endpoint   = event->endpoint,
                                           .bind_count = event->bind_count});
  case xRtcIceEventKind_Gather:
  case xRtcIceEventKind_Release:
    return peerEmit(peer, &(xRtcPeerEvent){.kind       = event->kind == xRtcIceEventKind_Gather
                                                           ? xRtcPeerEventKind_Gather
                                                           : xRtcPeerEventKind_Release,
                                           .generation = event->generation,
                                           .endpoint   = event->endpoint});
  case xRtcIceEventKind_Signal:
    return peerLocalCandidate(peer, event);
  case xRtcIceEventKind_State:
    if (event->generation != state->generation) return xErrno_Ok;
    state->ice = event->state;
    peerChanged(peer);
    if (event->state == xRtcIceState_Failed)
      return peerRestartFailed(peer, event->generation,
                               event->error ? event->error : xErrno_SysError);
    break;
  case xRtcIceEventKind_Selected:
    return peerSelected(peer, &event->path);
  case xRtcIceEventKind_Writable:
    peerWritable(peer);
    break;
  }
  return xErrno_Ok;
}

xErrno peerDrainIce(RtcPeer *peer) {
  xRtcIceEvent event;
  xErrno       err;
  while ((err = xRtcIcePollEvent(peer->ice, &event)) == xErrno_Ok) {
    err = iceEvent(peer, &event);
    if (err) {
      if (peer->closing) return err;
      return peerFail(
        peer, event.kind == xRtcIceEventKind_Signal ? xRtcStage_Signaling : xRtcStage_Ice, err);
    }
  }
  if (err != xErrno_Again) return peerFail(peer, xRtcStage_Ice, err);
  xRtcPeerState *state = &peer->stats.state;
  if (state->has_path && !peer->closing) {
    // The old generation can lose consent while a restart is still checking.
    xRtcIcePath path;
    if (xRtcIceGetSelectedPath(peer->ice, &path) != xErrno_Ok) {
      state->has_path   = false;
      state->connection = xRtcConnectionState_Disconnected;
      peerChanged(peer);
    }
  }
  return xErrno_Ok;
}

static xErrno dtlsEvents(RtcPeer *peer) {
  xRtcDtlsEvent event;
  while (xRtcDtlsPollEvent(peer->dtls, &event) == xErrno_Ok) {
    if (event.kind == xRtcDtlsEventKind_Failed) return peerFail(peer, xRtcStage_Dtls, event.error);
    if (event.kind == xRtcDtlsEventKind_Closed) return xRtcPeerClose(peer, peer->now);
    if (event.kind == xRtcDtlsEventKind_Authenticated) {
      peer->authenticated               = true;
      peer->stats.dtls_authenticated_ns = peer->now;
      xErrno err                        = startAssociation(peer);
      if (err) return peerFail(peer, xRtcStage_Sctp, err);
    }
  }
  return xErrno_Ok;
}

static xErrno readCipher(RtcPeer *peer, bool *progress) {
  xRtcIceDatagram *packet = &peer->input;
  if (!packet->data) {
    xErrno err = xRtcIcePollRead(peer->ice, packet);
    if (err == xErrno_Again) return xErrno_Ok;
    if (err) return peerFail(peer, xRtcStage_Ice, err);
  }
  xErrno err = xErrno_Ok;
  // ICE accepts arbitrary native payloads. Only the WebRTC endpoint demuxes DTLS.
  if (packet->size >= 13 && packet->data[0] >= 20 && packet->data[0] <= 63)
    err = xRtcDtlsHandleRead(peer->dtls, peer->now, packet->data, packet->size);
  if (err == xErrno_Again) return xErrno_Ok;
  xRtcIceDatagramRelease(packet);
  *progress = true;
  return err ? peerFail(peer, xRtcStage_Dtls, err) : xErrno_Ok;
}

static xErrno writeCipher(RtcPeer *peer, bool *progress) {
  if (!peer->started || !peer->stats.state.has_path || peer->ice_closed) return xErrno_Ok;
  const uint8_t *data = peer->packet;
  size_t         size = peer->packet_size;
  if (!size) {
    xRtcDtlsWrite packet;
    xErrno        err = xRtcDtlsPollWrite(peer->dtls, peer->now, &packet);
    if (err == xErrno_Again) return xErrno_Ok;
    if (err) return peerFail(peer, xRtcStage_Dtls, err);
    data = packet.data;
    size = packet.size;
    if (peer->association.sctp_blocked) {
      err = xRtcSctpHandleWritable(peer->association.sctp, peer->now);
      if (err && err != xErrno_InvalidState) return peerFail(peer, xRtcStage_Sctp, err);
      peer->association.sctp_blocked = false;
    }
  }
  xErrno err = xRtcIceHandleWrite(peer->ice, peer->now, data, size);
  if (err == xErrno_Again) {
    // PollWrite consumed the DTLS packet. It cannot be borrowed across the
    // next DTLS call, even if that call is a timer or an unrelated read.
    if (!peer->packet_size) memcpy(peer->packet, data, size);
    peer->packet_size = size;
    return xErrno_Ok;
  }
  if (err) return peerFail(peer, xRtcStage_Ice, err);
  peer->packet_size = 0;
  *progress         = true;
  return xErrno_Ok;
}

static xErrno wakeChannels(RtcPeer *peer) {
  if (!peer->association.dc_blocked || !peer->association.connected) return xErrno_Ok;
  peer->association.dc_blocked = false;
  xRtcDcInput input            = {.kind = xRtcDcInputKind_Writable};
  return xRtcDcHandleInput(peer->association.channels, peer->now, &input);
}

static xErrno readPlain(RtcPeer *peer, bool *progress) {
  xRtcDtlsPlaintext packet;
  xErrno            err = xRtcDtlsPollRead(peer->dtls, &packet);
  if (err == xErrno_Again) return xErrno_Ok;
  if (err) return peerFail(peer, xRtcStage_Dtls, err);
  err = xRtcSctpHandleRead(peer->association.sctp, peer->now, packet.data, packet.size);
  if (err) return peerFail(peer, xRtcStage_Sctp, err);
  *progress = true;
  return wakeChannels(peer);
}

static xErrno writePlain(RtcPeer *peer, bool *progress) {
  if (peer->association.sctp_blocked || !peer->authenticated || !peer->stats.state.has_path)
    return xErrno_Ok;
  xRtcSctpWrite packet;
  xErrno        err = xRtcSctpPollWrite(peer->association.sctp, peer->now, &packet);
  if (err == xErrno_Again) return xErrno_Ok;
  if (err) return peerFail(peer, xRtcStage_Sctp, err);
  xErrno result = xRtcDtlsHandleWrite(peer->dtls, peer->now, packet.data, packet.size);
  err           = xRtcSctpHandleWriteResult(peer->association.sctp, peer->now, packet.id, result);
  if (err) return peerFail(peer, xRtcStage_Sctp, err);
  if (result == xErrno_Again) {
    peer->association.sctp_blocked = true;
    return xErrno_Ok;
  }
  if (result) return peerFail(peer, xRtcStage_Dtls, result);
  ++peer->stats.sctp_packets_sent;
  *progress = true;
  return xErrno_Ok;
}

static xErrno sctpEvents(RtcPeer *peer) {
  xRtcSctpEvent event;
  while (xRtcSctpPollEvent(peer->association.sctp, &event) == xErrno_Ok) {
    xRtcDcInput input = {.stream = event.stream, .stream_generation = event.stream_generation};
    switch (event.kind) {
    case xRtcSctpEventKind_Connected: {
      xRtcSctpStats stats;
      xRtcSctpGetStats(peer->association.sctp, &stats);
      input.kind        = xRtcDcInputKind_Ready;
      input.role        = peer->role == xRtcDtlsRole_Client ? xRtcDcRole_Client : xRtcDcRole_Server;
      input.max_streams = stats.inbound_streams < stats.outbound_streams ? stats.inbound_streams
                                                                         : stats.outbound_streams;
      peer->association.connected   = true;
      peer->stats.sctp_connected_ns = peer->now;
      peer->stats.state.connection  = xRtcConnectionState_Connected;
      peerChanged(peer);
      break;
    }
    case xRtcSctpEventKind_StreamReleased:
      input.kind  = xRtcDcInputKind_Released;
      input.bytes = event.value;
      break;
    case xRtcSctpEventKind_StreamReset:
      input.kind = xRtcDcInputKind_StreamReset;
      break;
    case xRtcSctpEventKind_Closed:
      return xRtcPeerClose(peer, peer->now);
    case xRtcSctpEventKind_Failed:
      return peerFail(peer, xRtcStage_Sctp, event.error);
    default:
      continue;
    }
    xErrno err = xRtcDcHandleInput(peer->association.channels, peer->now, &input);
    if (err) return peerFail(peer, xRtcStage_Channel, err);
    peerWritable(peer);
  }
  return xErrno_Ok;
}

static xErrno readMessage(RtcPeer *peer, bool draining, bool *progress) {
  PeerAssociation *association = &peer->association;
  xRtcSctpRead    *read        = &association->held;
  if (!read->data) {
    xErrno err = xRtcSctpPollRead(association->sctp, read);
    if (err == xErrno_Again) return xErrno_Ok;
    if (err) return err;
  }
  xRtcDcInput input      = {.kind              = xRtcDcInputKind_Data,
                            .stream            = read->stream,
                            .stream_generation = read->stream_generation,
                            .ppid              = read->ppid,
                            .data              = read->data,
                            .size              = read->size};
  bool        control    = input.ppid == XRTC_DC_PPID_DCEP;
  bool        over_limit = !control && input.size > peer->config.max_incoming_bytes;
  xErrno      err        = xErrno_Ok;
  if (over_limit)
    err = xErrno_Busy;
  else if (!draining || !control)
    err = xRtcDcHandleInput(association->channels, peer->now, &input);
  if (over_limit || err == xErrno_Again || err == xErrno_InvalidArg) {
    // The manager drains after every read. A full manager means this stream
    // exceeded its OPEN or pre-ACK allowance, not application backpressure.
    uint32_t request;
    xErrno   cause = err == xErrno_Again ? xErrno_Busy : err;
    err            = draining ? xErrno_Ok
                              : xRtcSctpResetStream(association->sctp, peer->now, input.stream, &request);
    if (err == xErrno_Again) return xErrno_Ok;
    if (!err || err == xErrno_NotSupported)
      err = xRtcDcFailStream(association->channels, input.stream, input.stream_generation, cause);
  }
  xRtcSctpReadRelease(read);
  *progress = true;
  return err;
}

static xErrno submitChannel(RtcPeer *peer, bool *progress) {
  xRtcDcOutgoing out;
  xErrno         err = xRtcDcPollOutgoing(peer->association.channels, peer->now, &out);
  if (err == xErrno_Ok) {
    xRtcSctpMessage msg = {.stream      = out.stream,
                           .ppid        = out.ppid,
                           .ordered     = out.ordered,
                           .reliability = out.reliability,
                           .data        = out.data,
                           .size        = out.size};
    msg.reliability_value =
      out.reliability == xRtcDcReliability_MaxLifetimeMs ? out.max_lifetime : out.max_retransmits;
    xErrno result = xRtcSctpHandleWrite(peer->association.sctp, peer->now, &msg);
    err           = xRtcDcHandleWriteResult(peer->association.channels, peer->now, out.id, result);
    if (err) return peerFail(peer, xRtcStage_Channel, err);
    if (result == xErrno_Again)
      peer->association.dc_blocked = true;
    else {
      *progress = true;
      peerWritable(peer);
    }
  } else if (err != xErrno_Again)
    return peerFail(peer, xRtcStage_Channel, err);

  xRtcDcResetRequest reset;
  err = xRtcDcPollReset(peer->association.channels, &reset);
  if (err == xErrno_Again) return xErrno_Ok;
  if (err) return peerFail(peer, xRtcStage_Channel, err);
  uint32_t request;
  xErrno   result = xRtcSctpResetStream(peer->association.sctp, peer->now, reset.stream, &request);
  err             = xRtcDcHandleResetResult(peer->association.channels, reset.id, result);
  if (err) return peerFail(peer, xRtcStage_Channel, err);
  if (result == xErrno_Again)
    peer->association.dc_blocked = true;
  else
    *progress = true;
  return xErrno_Ok;
}

static xErrno peerChannelEvents(RtcPeer *peer, bool *progress, xRtcStage failure_stage) {
  xRtcDcEvent dc;
  while (xRtcDcPollEvent(peer->association.channels, &dc) == xErrno_Ok) {
    *progress = true;
    if (dc.kind == xRtcDcEventKind_Message) {
      xErrno err = peerQueueMessage(peer, &dc);
      if (err) {
        xRtcDcMessageRelease(NULL, dc.data);
        return err;
      }
      continue;
    }
    xRtcPeerEvent event = {.channel_id = peerId(peer, dc.channel_id),
                           .generation = peer->signaling.active ? peer->signaling.active->generation
                                                                : peer->stats.state.generation,
                           .error      = dc.error};
    switch (dc.kind) {
    case xRtcDcEventKind_IncomingChannel:
      event.kind = xRtcPeerEventKind_IncomingChannel;
      break;
    case xRtcDcEventKind_ChannelOpen:
      event.kind = xRtcPeerEventKind_ChannelOpen;
      peerWritable(peer);
      break;
    case xRtcDcEventKind_ChannelClose:
      event.kind = xRtcPeerEventKind_ChannelClosed;
      peerRetireReads(&peer->inbox, event.channel_id);
      if (event.error) event.failed_stage = failure_stage;
      break;
    default:
      continue;
    }
    if (dc.kind == xRtcDcEventKind_IncomingChannel || dc.kind == xRtcDcEventKind_ChannelClose) {
      xRtcChannelInfo info;
      xErrno          err = xRtcPeerGetChannel(peer, event.channel_id, &info);
      if (err) return err;
      event.channel.options    = info.options;
      event.channel.has_stream = info.has_stream;
      event.channel.stream     = info.stream;
    }
    xErrno err = peerEmit(peer, &event);
    if (err) return err;
  }
  if (peer->association.sctp && (*progress || peer->association.held.data)) peerUpdateWindow(peer);
  return xErrno_Ok;
}

// Close, failure and replacement all transfer complete reads before the
// terminal notices. Previously completed resets keep their original result.
xErrno peerCloseChannels(RtcPeer *peer, xRtcStage stage, xErrno cause) {
  bool progress = false;
  for (;;) {
    xErrno err = peerChannelEvents(peer, &progress, xRtcStage_Channel);
    if (err) return err;
    if (!peer->association.connected) break;
    progress = false;
    err      = readMessage(peer, true, &progress);
    if (err) return err;
    if (!progress) break;
  }
  xErrno err = xRtcDcClose(peer->association.channels, cause);
  return err ? err : peerChannelEvents(peer, &progress, stage);
}

static xErrno step(RtcPeer *peer, bool *progress) {
  xErrno err = xErrno_Ok;
  if (peer->started && peer->stats.state.has_path) {
    err = readCipher(peer, progress);
    if (!err) err = dtlsEvents(peer);
    if (err || peer->closing) return err;
  }
  if (peer->association.sctp) {
    err = readPlain(peer, progress);
    if (!err) err = sctpEvents(peer);
    if (err || peer->closing) return err;
    if (peer->association.connected) {
      err = readMessage(peer, false, progress);
      if (err) return peerFail(peer, xRtcStage_Channel, err);
      err = submitChannel(peer, progress);
      if (err) return err;
    }
  }
  // Finish transferring reads before building a SACK. A message moved to
  // the backlog still consumes its SCTP credit throughout this step.
  err = peerChannelEvents(peer, progress, xRtcStage_Channel);
  if (err) return peerFail(peer, xRtcStage_Channel, err);
  if (peer->association.sctp) {
    err = writePlain(peer, progress);
    if (err) return err;
  }
  return writeCipher(peer, progress);
}

xErrno peerDrive(RtcPeer *peer) {
  peer->more = false;
  xErrno err = peerDrainIce(peer);
  if (err) return err;
  for (unsigned i = 0; i < RTC_PUMP_BUDGET; ++i) {
    bool progress = false;
    if (peer->closing) return writeCipher(peer, &progress);
    err = step(peer, &progress);
    if (err || !progress) return err;
  }
  // Yield to the host even when a single input makes many fragments ready.
  peer->more = true;
  return xErrno_Ok;
}

xErrno xRtcPeerPollTimeout(xRtcPeerConnection handle, uint64_t *deadline) {
  RtcPeer *peer = handle;
  if (!peer || !deadline) return xErrno_InvalidArg;
  if (peer->closing) return xErrno_Again;
  uint64_t next = peer->more ? peer->now : UINT64_MAX;
  uint64_t due;
  xErrno   err = xRtcIcePollTimeout(peer->ice, &due);
  if (err && err != xErrno_Again) return err;
  if (!err && due < next) next = due;
  if (peer->started && !xRtcDtlsPollTimeout(peer->dtls, &due) && due < next) next = due;
  if (peer->association.sctp && !xRtcSctpPollTimeout(peer->association.sctp, &due) && due < next)
    next = due;
  if (next == UINT64_MAX) return xErrno_Again;
  *deadline = next > peer->now ? next : peer->now;
  return xErrno_Ok;
}

xErrno peerTick(RtcPeer *peer) {
  if (peer->closing) return xErrno_Ok;
  uint64_t due;
  bool     work = peer->more;
  xErrno   err  = xRtcIcePollTimeout(peer->ice, &due);
  if (err && err != xErrno_Again) return peerFail(peer, xRtcStage_Ice, err);
  if (!err && due <= peer->now) {
    err = xRtcIceHandleTimeout(peer->ice, peer->now);
    if (err) return peerFail(peer, xRtcStage_Ice, err);
    err = peerDrainIce(peer);
    if (err) return err;
    work = true;
  }
  if (peer->started && !xRtcDtlsPollTimeout(peer->dtls, &due) && due <= peer->now) {
    err = xRtcDtlsHandleTimeout(peer->dtls, peer->now);
    if (err) return peerFail(peer, xRtcStage_Dtls, err);
    work = true;
  }
  if (peer->association.sctp && !xRtcSctpPollTimeout(peer->association.sctp, &due) &&
      due <= peer->now) {
    err = xRtcSctpHandleTimeout(peer->association.sctp, peer->now);
    if (err) return peerFail(peer, xRtcStage_Sctp, err);
    err = wakeChannels(peer);
    if (err) return peerFail(peer, xRtcStage_Channel, err);
    work = true;
  }
  return work ? peerDrive(peer) : xErrno_Ok;
}

xErrno xRtcPeerHandleTimeout(xRtcPeerConnection handle, uint64_t now) {
  RtcPeer *peer = handle;
  if (!peer || now < peer->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (peer->closing) return xErrno_Ok;
  return peerEnter(peer, now);
}

xErrno xRtcPeerClose(xRtcPeerConnection handle, uint64_t now) {
  RtcPeer *peer = handle;
  if (!peer || now < peer->now || now == UINT64_MAX) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->closing) return xErrno_Ok;
  peer->now     = now;
  peer->closing = true;
  peer->more = peer->writable_pending = false;
  xRtcPeerState *state                = &peer->stats.state;
  state->signaling                    = xRtcSignalingState_Closed;
  state->connection                   = xRtcConnectionState_Closed;
  state->ice                          = xRtcIceState_Closed;
  peerChanged(peer);
  bool   progress = false;
  xErrno result   = peerCloseChannels(peer, xRtcStage_None, xErrno_Ok);
  // A whole-peer close is best-effort. Queue SHUTDOWN and close_notify on
  // the currently authorized path, then let PollWrite drain ICE and TURN.
  if (peer->association.sctp) {
    xRtcSctpClose(peer->association.sctp, now);
    writePlain(peer, &progress);
  }
  if (peer->started) {
    xRtcDtlsClose(peer->dtls, now);
    writeCipher(peer, &progress);
  }
  if (!state->has_path) {
    xRtcIceGetStats(peer->ice, &peer->stats.ice);
    xRtcIceClose(peer->ice);
    peer->ice_closed = true;
    xErrno err       = peerDrainIce(peer);
    if (err) return err;
  }
  return result;
}
