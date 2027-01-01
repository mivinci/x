/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_PEER_PRIVATE_H
#define XRTC_PEER_PRIVATE_H

#include "peer_connection.h"
#include "sdp_private.h"

#include <x/base/list.h>
#include <x/base/map.h>

#include "datachannel/datachannel_private.h"
#include "dtls/dtls_private.h"
#include "sctp/sctp_private.h"

#define RTC_EVENT_LIMIT 2048
#define RTC_PUMP_BUDGET 128
#define RTC_OLD_UFRAGS  8

typedef struct PeerEvent {
  struct PeerEvent *next;
  xRtcPeerEvent     value;
} PeerEvent;

// The application owns reads by logical channel ID, even after the SCTP
// stream has been reset or the whole association has been replaced.
typedef struct {
  xMap     by_channel;
  xList    ready;
  xList    backlog;
  size_t   backlog_count;
  uint64_t backlog_bytes;
} PeerInbox;

typedef struct {
  xRtcSdpConfig      local;
  xRtcSdpCandidate  *candidates;
  size_t             capacity;
  xRtcSdpDescription remote;
  xRtcSdpText        draft;
  uint8_t            seed[XRTC_PEER_SEED_SIZE];
  uint8_t            ice_seed[XRTC_ICE_SEED_SIZE];
  uint64_t           negotiation;
  uint64_t           generation;
  bool               has_remote;
  bool               committed;
  bool               new_ice;
  bool               restart_requested;
  bool               published;
} PeerRound;

typedef struct PeerTrickle {
  struct PeerTrickle *next;
  xRtcSdpCandidate    candidate;
  char                mid[XRTC_MID_MAX + 1];
  uint64_t            negotiation;
  bool                end;
} PeerTrickle;

// An offer draft, a committed exchange awaiting nomination and the current
// path have different lifetimes. Only one exchange may be in flight.
typedef struct {
  PeerRound   *pending;
  PeerRound   *switching;
  PeerRound   *active;
  bool         restart;
  uint64_t     session_id;
  uint64_t     session_version;
  uint64_t     next_negotiation;
  PeerTrickle *early;
  size_t       early_count;
  char         retired[RTC_OLD_UFRAGS][XRTC_ICE_CREDENTIAL_MAX + 1];
  size_t       retire_index;
} PeerSignaling;

typedef struct {
  uint64_t    generation;
  uint32_t    endpoint;
  xRtcAddress source;
  size_t      size;
  uint8_t     data[XRTC_DTLS_PACKET_MAX];
} PeerHello;

// Stream IDs, credits and unsent work all belong to one SCTP association.
// DTLS can outlive it when only the negotiated SCTP ports change.
typedef struct {
  xRtcSctp      sctp;
  xRtcDcManager channels;
  uint32_t      epoch;
  bool          connected;
  bool          sctp_blocked;
  bool          dc_blocked;
  xRtcSctpRead  held;
} PeerAssociation;

typedef struct {
  xRtcPeerConfig   config;
  xRtcPeerStats    stats;
  PeerSignaling    signaling;
  PeerAssociation  association;
  PeerInbox        inbox;
  xRtcIceTransport ice;
  xRtcDtls         dtls;
  xRtcDtlsRole     role;
  bool             started;
  bool             authenticated;
  bool             closing;
  bool             ice_closed;
  bool             state_pending;
  bool             writable_pending;
  bool             more;
  uint64_t         now;
  uint64_t         pending_write;
  PeerHello       *hello;
  PeerEvent       *events;
  PeerEvent       *last_event;
  size_t           event_count;
  xRtcIceDatagram  input;
  size_t           packet_size;
  uint8_t          packet[XRTC_DTLS_PACKET_MAX];
} RtcPeer;

static inline xRtcChannelId peerId(const RtcPeer *peer, uint64_t native_id) {
  return ((uint64_t)peer->association.epoch << 32) | native_id;
}

static inline bool peerOwnsChannel(const RtcPeer *peer, xRtcChannelId id) {
  return id && (id >> 32) == peer->association.epoch;
}

XCAPI_LOCAL(xErrno) peerEnter(RtcPeer *peer, uint64_t now);
XCAPI_LOCAL(xErrno) peerEmit(RtcPeer *peer, const xRtcPeerEvent *event);
XCAPI_LOCAL(void) peerChanged(RtcPeer *peer);
XCAPI_LOCAL(void) peerWritable(RtcPeer *peer);
XCAPI_LOCAL(xErrno) peerFail(RtcPeer *peer, xRtcStage stage, xErrno error);
XCAPI_LOCAL(xErrno) peerDrive(RtcPeer *peer);
XCAPI_LOCAL(xErrno) peerCloseChannels(RtcPeer *peer, xRtcStage stage, xErrno cause);
XCAPI_LOCAL(xErrno) peerCreateChannels(const xRtcPeerConfig *config, xRtcDcManager *out);
XCAPI_LOCAL(xErrno) peerQueueMessage(RtcPeer *peer, const xRtcDcEvent *message);
XCAPI_LOCAL(void) peerRetireReads(PeerInbox *inbox, xRtcChannelId id);
XCAPI_LOCAL(void) peerFreeInbox(PeerInbox *inbox);
XCAPI_LOCAL(void) peerUpdateWindow(RtcPeer *peer);
XCAPI_LOCAL(xErrno) peerTick(RtcPeer *peer);
XCAPI_LOCAL(xErrno) peerDrainIce(RtcPeer *peer);
XCAPI_LOCAL(xErrno) peerLocalCandidate(RtcPeer *peer, const xRtcIceEvent *event);
XCAPI_LOCAL(xErrno) peerSelected(RtcPeer *peer, const xRtcIcePath *path);
XCAPI_LOCAL(xErrno) peerRestartFailed(RtcPeer *peer, uint64_t generation, xErrno error);
XCAPI_LOCAL(void) peerFreeSignaling(PeerSignaling *signaling);
XCAPI_LOCAL(void) peerChannelsChanged(RtcPeer *peer);
XCAPI_LOCAL(bool) peerNeedsNegotiation(const RtcPeer *peer);
XCAPI_LOCAL(xErrno)
peerStartTransport(RtcPeer *peer, xRtcDtlsRole role, bool reuse_dtls, bool reuse_sctp);
XCAPI_LOCAL(void) peerStopTransport(RtcPeer *peer);

#endif /* XRTC_PEER_PRIVATE_H */
