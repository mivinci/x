/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_PEER_CONNECTION_H
#define XRTC_PEER_CONNECTION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <x/rtc/ice.h>

/**
 * A single-component WebRTC DataChannel peer. The caller owns the network,
 * scheduling and signaling. Serialize all operations and supply nondecreasing
 * nanoseconds (zero is valid). Inputs are borrowed for the duration of a call.
 * No application callbacks run from the protocol.
 */
XDEF_HANDLE(xRtcPeerConnection);
typedef uint64_t xRtcChannelId;

#define XRTC_PEER_SEED_SIZE 32
#define XRTC_MID_MAX        256
#define XRTC_LABEL_MAX      255
#define XRTC_PROTOCOL_MAX   255

XDEF_ENUM(xRtcSignalingMode){
  xRtcSignalingMode_Trickle,
  xRtcSignalingMode_Complete,
};

XDEF_ENUM(xRtcSignalingState){
  xRtcSignalingState_Stable,
  xRtcSignalingState_HaveLocalOffer,
  xRtcSignalingState_HaveRemoteOffer,
  xRtcSignalingState_Closed,
};

XDEF_ENUM(xRtcConnectionState){
  xRtcConnectionState_New,          xRtcConnectionState_Connecting, xRtcConnectionState_Connected,
  xRtcConnectionState_Disconnected, xRtcConnectionState_Failed,     xRtcConnectionState_Closed,
};

XDEF_ENUM(xRtcStage){
  xRtcStage_None, xRtcStage_Signaling, xRtcStage_Ice,
  xRtcStage_Dtls, xRtcStage_Sctp,      xRtcStage_Channel,
};

XDEF_ENUM(xRtcSignalKind){
  xRtcSignalKind_Offer,
  xRtcSignalKind_Answer,
  xRtcSignalKind_Candidate,
  xRtcSignalKind_EndOfCandidates,
};

/** data is SDP or a browser candidate string, without the trailing NUL.
 * Supply the offer's negotiation identifier on its answer when signaling
 * supports it. Zero denotes an untagged remote description. A candidate
 * arriving before its description must identify its ICE ufrag. */
XDEF_STRUCT(xRtcSignal) {
  xRtcSignalKind kind;
  uint64_t       negotiation;
  const char    *data;
  size_t         size;
  char           mid[XRTC_MID_MAX + 1];
  char           ufrag[XRTC_ICE_CREDENTIAL_MAX + 1];
  uint16_t       mline_index;
};

XDEF_ENUM(xRtcReliability){
  xRtcReliability_Reliable,
  xRtcReliability_MaxRetransmits,
  xRtcReliability_MaxLifetimeMs,
};

/** Zero initialization selects ordered reliable delivery. A retransmit
 * limit of zero sends a message once and then abandons it on loss. */
XDEF_STRUCT(xRtcChannelOptions) {
  char            label[XRTC_LABEL_MAX + 1];
  char            protocol[XRTC_PROTOCOL_MAX + 1];
  bool            unordered;
  xRtcReliability reliability;
  uint32_t        reliability_value;
};

XDEF_ENUM(xRtcChannelState){
  xRtcChannelState_Connecting, xRtcChannelState_Open,   xRtcChannelState_Closing,
  xRtcChannelState_Closed,     xRtcChannelState_Failed,
};

XDEF_STRUCT(xRtcChannelInfo) {
  xRtcChannelId      id;
  xRtcChannelOptions options;
  xRtcChannelState   state;
  bool               has_stream;
  uint16_t           stream;
  size_t             buffered_bytes;
  size_t             queued_messages;
};

/** Immutable metadata for an incoming or retired channel. A local channel
 * can close before it has been assigned an SCTP stream. */
XDEF_STRUCT(xRtcChannelDescriptor) {
  xRtcChannelOptions options;
  bool               has_stream;
  uint16_t           stream;
};

/** Coalesced mutable state for a live channel. Readable means at least one
 * message arrived since the previous update. PollRead consumes the messages. */
XDEF_STRUCT(xRtcChannelUpdate) {
  xRtcChannelState state;
  bool             has_stream;
  uint16_t         stream;
  size_t           buffered_bytes;
  bool             readable;
};

XDEF_STRUCT(xRtcMessage) {
  xRtcChannelId  channel_id;
  bool           text; /**< Empty text and empty binary are distinct messages. */
  const uint8_t *data;
  size_t         size;
};

XDEF_STRUCT(xRtcPeerConfig) {
  xRtcIceConfig     ice;
  xRtcSignalingMode signaling;
  uint16_t          sctp_port;             /**< Default 5000. */
  uint32_t          max_channels;          /**< Default 64 simultaneous channels. */
  uint32_t          max_message_size;      /**< Default 262144 bytes. */
  uint32_t          max_buffered_bytes;    /**< Outbound budget, default 1048576. */
  uint32_t          max_queued_messages;   /**< Outbound messages per channel, default 64. */
  uint32_t          max_incoming_bytes;    /**< Application receive queue, default 1048576. */
  uint32_t          max_incoming_messages; /**< Application receive queue, default 128. */
  uint32_t          handshake_timeout_ms;  /**< DTLS handshake budget, default 10000. */
};

XDEF_STRUCT(xRtcPeerState) {
  uint64_t version;
  uint64_t generation; /**< Current ICE negotiation, possibly newer than path.generation. */
  xRtcSignalingState  signaling;
  xRtcIceState        ice;
  xRtcConnectionState connection;
  bool                negotiation_needed; /**< A local offer is needed and can be committed now. */
  bool                gathering_done;
  bool                has_path;
  xRtcIcePath         path;
  xRtcStage           failed_stage;
  xErrno              error;
};

XDEF_STRUCT(xRtcPeerStats) {
  xRtcPeerState state;
  xRtcIceStats  ice;
  uint64_t      association;
  uint64_t      dtls_authenticated_ns;
  uint64_t      sctp_connected_ns;
  uint64_t      sctp_packets_sent;
  uint64_t      sctp_retransmissions;
  uint64_t      received_messages;
  uint64_t      sent_messages;
  uint32_t      max_send_size;
  /** Application queue only. Backlogged messages still consume SCTP credit. */
  size_t queued_incoming_bytes;
  size_t queued_incoming_messages;
};

XDEF_ENUM(xRtcPeerEventKind){
  xRtcPeerEventKind_Gather,          xRtcPeerEventKind_Release,
  xRtcPeerEventKind_Signal,          xRtcPeerEventKind_State,
  xRtcPeerEventKind_IncomingChannel, xRtcPeerEventKind_ChannelOpen,
  xRtcPeerEventKind_ChannelClosed,   xRtcPeerEventKind_Writable,
  xRtcPeerEventKind_RestartFailed,   xRtcPeerEventKind_ChannelUpdate,
  xRtcPeerEventKind_BindBirthday, /**< Same contract as xRtcIceEventKind_BindBirthday. */
};

/** Gather and Release carry the same generation/endpoint contract as xice.
 * State and Writable are notifications to query the latest snapshot.
 * Signal owns signal.data. IncomingChannel and ChannelClosed carry their
 * channel metadata by value, even if the stream has since been reused.
 * ChannelUpdate carries the latest mutable values in update. ChannelClosed
 * supersedes pending updates. Drain the remaining reads by channel_id. */
XDEF_STRUCT(xRtcPeerEvent) {
  xRtcPeerEventKind kind;
  uint64_t          generation;
  uint32_t          endpoint;
  xRtcChannelId     channel_id;
  xErrno            error;
  xRtcStage         failed_stage; /**< Origin of error, including a propagated peer failure. */
  /* Keep the original event size and signal offset for existing callers. */
#if defined(__GNUC__) && !defined(__cplusplus) && __STDC_VERSION__ < 201112L
  __extension__
#endif
    union {
    xRtcSignal            signal;
    xRtcChannelUpdate     update;
    xRtcChannelDescriptor channel;
    uint32_t              bind_count; /**< BindBirthday only. */
  };
};

/** Creates an idle peer. Pass NULL to select defaults. */
XCAPI(xErrno) xRtcPeerCreate(const xRtcPeerConfig *config, xRtcPeerConnection *out);

/** Set the optional prediction limit before the first ICE generation.
 * Defaults to zero. See xRtcIceSetPortStrategy. */
XCAPI(xErrno)
xRtcPeerSetPortStrategy(xRtcPeerConnection peer, const xRtcIcePortStrategy *strategy);

/** Optional per-generation birthday budget. See xRtcIceSetBirthdayLimit. */
XCAPI(xErrno) xRtcPeerSetBirthdayLimit(xRtcPeerConnection peer, uint32_t limit);

/** Prepare a local Offer or Answer without starting gathering. Repeated
 * previews return owned copies of the same draft. The host supplies a fresh
 * cryptographically random seed for each new draft or implicit commit. */
XCAPI(xErrno) xRtcPeerCreateDescription(xRtcPeerConnection peer, uint64_t now_ns,
                                        const uint8_t seed[XRTC_PEER_SEED_SIZE], xRtcSignal *out);
XCAPI(void)   xRtcSignalRelease(xRtcSignal *draft);
/** Commit a matching draft (seed may be NULL) or create and commit one
 * atomically (draft NULL). Publish only signals obtained from PollEvent. */
XCAPI(xErrno) xRtcPeerSetLocalDescription(xRtcPeerConnection peer, uint64_t now_ns,
                                          const uint8_t     seed[XRTC_PEER_SEED_SIZE],
                                          const xRtcSignal *draft);
/** A colliding offer returns AlreadyExists. Roll back before accepting it.
 * Stale generations return NotFound. */
XCAPI(xErrno) xRtcPeerApplyRemoteSignal(xRtcPeerConnection peer, uint64_t now_ns,
                                        const xRtcSignal *signal);
XCAPI(xErrno) xRtcPeerRestartIce(xRtcPeerConnection peer);
XCAPI(xErrno) xRtcPeerRollback(xRtcPeerConnection peer, uint64_t now_ns);

/** IDs are stable for the peer's lifetime, including across stream reuse. */
XCAPI(xErrno) xRtcPeerCreateDataChannel(xRtcPeerConnection peer, const xRtcChannelOptions *options,
                                        xRtcChannelId *out);
/** A channel remains queryable through its queued IncomingChannel and
 * ChannelOpen events. After polling ChannelClosed its snapshot may expire. */
XCAPI(xErrno) xRtcPeerGetChannel(xRtcPeerConnection peer, xRtcChannelId id, xRtcChannelInfo *out);
XCAPI(xErrno) xRtcPeerCloseChannel(xRtcPeerConnection peer, xRtcChannelId id);
/** Readiness never reserves capacity. Again means opening or backpressure. */
XCAPI(xErrno) xRtcPeerCanWrite(xRtcPeerConnection peer, xRtcChannelId id, size_t size);
/** Accept a complete application message, or leave ownership with the caller. */
XCAPI(xErrno) xRtcPeerHandleWrite(xRtcPeerConnection peer, uint64_t now_ns, const xRtcMessage *msg);
/** Poll the oldest unread message on id, or in global arrival order for 0.
 * A specific channel can drain its backlog while others fill the queue.
 * Messages keep their original ID across resets and association replacement.
 * An owned message can outlive the peer. Release it exactly once. */
XCAPI(xErrno) xRtcPeerPollRead(xRtcPeerConnection peer, xRtcChannelId id, xRtcMessage *out);
XCAPI(void)   xRtcMessageRelease(xRtcMessage *msg);

XCAPI(xErrno) xRtcPeerHandleEvent(xRtcPeerConnection peer, uint64_t now_ns,
                                  const xRtcIceInput *input);
XCAPI(xErrno) xRtcPeerAddRelay(xRtcPeerConnection peer, uint64_t now_ns, const xRtcIceRelay *relay);
XCAPI(xErrno) xRtcPeerHandleRead(xRtcPeerConnection peer, uint64_t now_ns, uint64_t generation,
                                 uint32_t endpoint, const xRtcAddress *source, const uint8_t *data,
                                 size_t size);
/** Borrow one packet. The next mutating call must be HandleWriteResult
 * for its ID. Again retains the packet until an endpoint Writable event. */
XCAPI(xErrno) xRtcPeerPollWrite(xRtcPeerConnection peer, uint64_t now_ns, xRtcIceWrite *out);
XCAPI(xErrno) xRtcPeerHandleWriteResult(xRtcPeerConnection peer, uint64_t now_ns, uint64_t id,
                                        xErrno result);
XCAPI(xErrno) xRtcPeerPollTimeout(xRtcPeerConnection peer, uint64_t *deadline_ns);
XCAPI(xErrno) xRtcPeerHandleTimeout(xRtcPeerConnection peer, uint64_t now_ns);
/** Events are owned independently of the peer, including signal text.
 * A completed ChannelClosed keeps its result across later peer failures.
 * Drain both events and reads on shutdown to retrieve all accepted tails. */
XCAPI(xErrno) xRtcPeerPollEvent(xRtcPeerConnection peer, xRtcPeerEvent *out);
XCAPI(void)   xRtcPeerEventRelease(xRtcPeerEvent *event);
XCAPI(xErrno) xRtcPeerGetState(xRtcPeerConnection peer, xRtcPeerState *out);
XCAPI(xErrno) xRtcPeerGetStats(xRtcPeerConnection peer, xRtcPeerStats *out);
/** Idempotent. Drain final writes and Release events or destroy immediately
 * after detaching the driver. The host always closes its own network handles. */
XCAPI(xErrno) xRtcPeerClose(xRtcPeerConnection peer, uint64_t now_ns);
XCAPI(void)   xRtcPeerDestroy(xRtcPeerConnection peer);

#endif /* XRTC_PEER_CONNECTION_H */
