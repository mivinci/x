/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_DATACHANNEL_DATACHANNEL_PRIVATE_H
#define XRTC_DATACHANNEL_DATACHANNEL_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * Sans-I/O DataChannel and DCEP manager for one SCTP association. Calls on one
 * manager are serialized by the host. The manager owns no sockets, event loop,
 * timer, thread, global state or application callback. Data kept past a call
 * is copied. The host supplies SCTP delivery, association readiness and
 * bidirectional stream-reset completion through explicit inputs and results.
 * Channel IDs, operation IDs and stream generations are association-local.
 * On association replacement, create a new manager and filter old inputs by
 * association before dispatch. now_ns is nondecreasing, including zero.
 */
XDEF_HANDLE(xRtcDcManager);

#define XRTC_DC_LABEL_MAX         255
#define XRTC_DC_PROTOCOL_MAX      255
#define XRTC_DC_PPID_DCEP         50
#define XRTC_DC_PPID_STRING       51
#define XRTC_DC_PPID_BINARY       53
#define XRTC_DC_PPID_STRING_EMPTY 56
#define XRTC_DC_PPID_BINARY_EMPTY 57

XDEF_ENUM(xRtcDcRole){
  xRtcDcRole_Client, /**< DTLS client: locally created streams use even numbers. */
  xRtcDcRole_Server, /**< DTLS server: locally created streams use odd numbers. */
};

XDEF_ENUM(xRtcDcState){
  xRtcDcState_Connecting, xRtcDcState_Open,   xRtcDcState_Closing,
  xRtcDcState_Closed,     xRtcDcState_Failed,
};

/** The three mutually exclusive reliability modes described by RFC 8832. */
XDEF_ENUM(xRtcDcReliability){
  xRtcDcReliability_Reliable,
  xRtcDcReliability_MaxRetransmits,
  xRtcDcReliability_MaxLifetimeMs,
};

XDEF_STRUCT(xRtcDcConfig) {
  uint32_t max_channels;       /**< 0 selects 64. */
  uint32_t max_receive_queue;  /**< Complete inbound messages per channel; 0 selects 64. */
  uint32_t max_send_queue;     /**< Queued outbound messages per channel; 0 selects 64. */
  uint32_t max_message_size;   /**< 0 selects 262144 bytes. */
  uint64_t max_buffered_bytes; /**< Shared send budget. Zero selects 1048576. */
  uint32_t max_streams;        /**< Local limit on stream count. Zero selects 65535. */
};

XDEF_STRUCT(xRtcDcReliabilityOptions) {
  xRtcDcReliability mode;
  uint32_t          value; /**< Retransmit limit or lifetime; ignored for Reliable. */
};

/** Options copied at creation. Set ordered = true for the ordered reliable default. */
XDEF_STRUCT(xRtcDcChannelOptions) {
  bool                     ordered; /**< Set true for ordered delivery. */
  xRtcDcReliabilityOptions reliability;
  char                     label[XRTC_DC_LABEL_MAX + 1];
  char                     protocol[XRTC_DC_PROTOCOL_MAX + 1];
};

XDEF_STRUCT(xRtcDcMessage) {
  bool           text; /**< True for UTF-8 text, false for binary. */
  const uint8_t *data;
  size_t         size;
};

/**
 * A zero-initialized send needs only channel_id, text, data and size. The
 * channel's DCEP options govern ordering and reliability in both directions.
 * Callers may also supply matching policy fields explicitly.
 */
XDEF_STRUCT(xRtcDcAppSend) {
  uint64_t          channel_id;      /**< Stable logical channel identifier. */
  bool              text;            /**< True for UTF-8 text, false for binary. */
  uint32_t          max_retransmits; /**< Valid only for MaxRetransmits; 0 is meaningful. */
  uint32_t          max_lifetime_ms; /**< Valid only for MaxLifetimeMs. */
  bool              ordered;
  xRtcDcReliability reliability;
  const uint8_t    *data; /**< Borrowed for the call; copied once accepted. */
  size_t            size; /**< Application bytes; empty text and binary remain distinct via ppid. */
};

XDEF_ENUM(xRtcDcSendStatus){
  xRtcDcSendStatus_Ok,        xRtcDcSendStatus_Again,  xRtcDcSendStatus_TooLarge,
  xRtcDcSendStatus_QueueFull, xRtcDcSendStatus_Closed, xRtcDcSendStatus_Invalid,
};

XDEF_STRUCT(xRtcDcSendResult) {
  xRtcDcSendStatus status;
  uint32_t         ppid;  /**< Wire PPID selected for the message when accepted. */
  xErrno           error; /**< The same value returned by HandleWrite. */
};

XDEF_ENUM(xRtcDcInputKind){
  xRtcDcInputKind_Ready,       /**< SCTP ready; supply the resolved DTLS role. */
  xRtcDcInputKind_Data,        /**< One complete inbound SCTP application message. */
  xRtcDcInputKind_StreamReset, /**< Bidirectional reset finished for one stream epoch. */
  xRtcDcInputKind_Released,    /**< Application bytes acknowledged or abandoned by SCTP. */
  xRtcDcInputKind_Writable,    /**< Retry prior Again output. */
};

XDEF_STRUCT(xRtcDcInput) {
  xRtcDcInputKind kind;
  xRtcDcRole      role;       /**< Valid for Ready; otherwise ignored. */
  uint64_t        channel_id; /**< Optional local target for reset/release. Zero for peer data. */
  uint16_t        stream;     /**< SCTP stream number for data, reset and release inputs. */
  uint32_t        stream_generation; /**< SCTP stream epoch; zero before the first reset. */
  uint32_t        ppid;              /**< SCTP PPID for data inputs. */
  const uint8_t  *data;              /**< Complete inbound message; borrowed for the call. */
  size_t          size;  /**< Nonzero data byte count; empty PPIDs use a wire size of 1. */
  uint64_t        bytes; /**< Application bytes released by SCTP, excluding DCEP/padding. */
  uint32_t max_streams;  /**< Ready only. min(inbound, outbound), zero uses the config limit. */
};

XDEF_STRUCT(xRtcDcOutgoing) {
  uint64_t          id; /**< Stable operation identifier for WriteResult. */
  uint64_t          channel_id;
  uint16_t          stream;
  uint32_t          stream_generation;
  uint32_t          ppid;
  bool              ordered;
  xRtcDcReliability reliability;
  uint32_t          max_retransmits;
  uint32_t          max_lifetime;
  const uint8_t    *data; /**< Borrowed until HandleWriteResult. */
  size_t            size; /**< Wire payload bytes; one padding byte for empty messages. */
};

XDEF_STRUCT(xRtcDcResetRequest) {
  uint64_t id; /**< Stable request identifier for HandleResetResult. */
  uint16_t stream;
  uint32_t stream_generation;
  bool     bidirectional;
};

XDEF_ENUM(xRtcDcEventKind){
  xRtcDcEventKind_ChannelOpen,     /**< Local ACK received or incoming channel accepted. */
  xRtcDcEventKind_IncomingChannel, /**< Remote OPEN registered and ACK accepted by SCTP. */
  xRtcDcEventKind_Message,         /**< One complete application message for an open channel. */
  xRtcDcEventKind_ChannelClose,  /**< Local close, remote reset or failed channel became closed. */
  xRtcDcEventKind_ResetComplete, /**< Stream can be reused after both directions reset. */
  xRtcDcEventKind_Failed,        /**< Association or channel failure confined to this manager. */
};

/** PollEvent transfers ownership of message data, including across close and destroy.
 * Release it once with xRtcDcMessageRelease(NULL, data). Empty messages have NULL data. */
XDEF_STRUCT(xRtcDcEvent) {
  xRtcDcEventKind kind;
  uint64_t        channel_id;
  uint16_t        stream;
  xRtcDcState     state;
  xRtcDcState     previous;
  bool            text;
  const uint8_t  *data;
  size_t          size;
  uint32_t        ppid;
  uint32_t        stream_generation;
  xErrno          error;
};

XDEF_STRUCT(xRtcDcUpdate) {
  uint64_t    channel_id;
  xRtcDcState state;
  bool        has_stream;
  uint16_t    stream;
  size_t      buffered_bytes;
  bool        readable;
};

XDEF_STRUCT(xRtcDcBacklog) {
  size_t   messages;
  uint64_t bytes;
};

XCAPI_LOCAL(bool) rtcDcValidUtf8(const uint8_t *data, size_t size);

/** RFC 8832 DCEP codec. Callers allocate storage; no buffers are retained. */
XCAPI_LOCAL(xErrno)
rtcDcepEncodeOpen(const xRtcDcChannelOptions *options, uint8_t *data, size_t capacity,
                  size_t *size);
XCAPI_LOCAL(xErrno)
rtcDcepDecodeOpen(const uint8_t *data, size_t size, xRtcDcChannelOptions *options);
XCAPI_LOCAL(bool) rtcDcepIsAck(const uint8_t *data, size_t size);
XCAPI_LOCAL(void) rtcDcepEncodeAck(uint8_t ack[1]);

/** Creates an idle manager. NULL selects defaults. Channels can be created before SCTP. */
XCAPI_LOCAL(xErrno) xRtcDcCreate(const xRtcDcConfig *config, xRtcDcManager *out);
XCAPI_LOCAL(size_t) xRtcDcActiveCount(xRtcDcManager mgr);
/** Discard this channel's unaccepted work and retain its failure notice.
 * The peer drives the actual SCTP reset before the slot can be reused. */
XCAPI_LOCAL(xErrno)
xRtcDcFailStream(xRtcDcManager mgr, uint16_t stream, uint32_t generation, xErrno cause);

/** Creates a local channel with a stable logical ID. Returns Again if capacity is exhausted. */
XCAPI_LOCAL(xErrno)
xRtcDcCreateChannel(xRtcDcManager mgr, const xRtcDcChannelOptions *options, uint64_t *channel_id);

/** Channel snapshots may be reclaimed on creation after terminal events and byte releases. */
XCAPI_LOCAL(xErrno)
xRtcDcChannelOptionsOf(xRtcDcManager mgr, uint64_t channel_id, xRtcDcChannelOptions *out);

/** Closes one channel by stable ID. Idempotent; returns NotFound for an unknown ID. */
XCAPI_LOCAL(xErrno) xRtcDcCloseChannel(xRtcDcManager mgr, uint64_t channel_id);

/**
 * Feed complete SCTP messages in delivery order. Again leaves the input with
 * the caller for retry after draining events. Deliver DCEP on PPID 50.
 * StreamReset is completion of BOTH directions, locally or remotely initiated.
 * Supply the epoch being closed. New messages use that epoch + 1. Released
 * always names the original epoch, even after reset. SCTP deduplicates DATA
 * and supplies exact release deltas, excluding DCEP and empty padding.
 */
XCAPI_LOCAL(xErrno) xRtcDcHandleInput(xRtcDcManager mgr, uint64_t now_ns, const xRtcDcInput *input);

/**
 * Check the same local limits as HandleWrite without copying or reserving data.
 * Again means connecting or temporarily out of message/byte capacity. InvalidArg
 * includes a size exceeding the hard limit. Check the peer SDP limit first.
 */
XCAPI_LOCAL(xErrno) xRtcDcCanWrite(xRtcDcManager mgr, uint64_t channel_id, size_t size);

/** Copies one application message for SCTP submission. Check the peer wire limit first. */
XCAPI_LOCAL(xErrno)
xRtcDcHandleWrite(xRtcDcManager mgr, uint64_t now_ns, const xRtcDcAppSend *send,
                  xRtcDcSendResult *result);

/** Polls a borrowed message. Immediately report its id with HandleWriteResult. */
XCAPI_LOCAL(xErrno) xRtcDcPollOutgoing(xRtcDcManager mgr, uint64_t now_ns, xRtcDcOutgoing *out);

/** Ok commits once. Again retains the head until Writable. Each poll gets a fresh id. */
XCAPI_LOCAL(xErrno)
xRtcDcHandleWriteResult(xRtcDcManager mgr, uint64_t now_ns, uint64_t id, xErrno result);

/** Polls one bidirectional reset request for SCTP, or Again. */
XCAPI_LOCAL(xErrno) xRtcDcPollReset(xRtcDcManager mgr, xRtcDcResetRequest *out);

/** Reports request acceptance only. Ok waits for StreamReset before reuse.
 * Again retains the request until Writable. Report one result per successful poll. */
XCAPI_LOCAL(xErrno) xRtcDcHandleResetResult(xRtcDcManager mgr, uint64_t id, xErrno result);

/** Polling a message transfers its payload and frees one receive slot. */
XCAPI_LOCAL(xErrno) xRtcDcPollEvent(xRtcDcManager mgr, xRtcDcEvent *out);

/** Messages still held by the manager, including data awaiting DCEP ACK.
 * Charge their wire bytes to SCTP until ownership transfers or is discarded. */
XCAPI_LOCAL(xRtcDcBacklog) xRtcDcGetBacklog(xRtcDcManager mgr);

/** Poll a coalesced change after draining events. A channel has at most one
 * pending update. Its terminal event supersedes the last update. */
XCAPI_LOCAL(xErrno) xRtcDcPollUpdate(xRtcDcManager mgr, xRtcDcUpdate *out);

/** Release each polled message once. The manager argument is optional and ignored. */
XCAPI_LOCAL(void) xRtcDcMessageRelease(xRtcDcManager mgr, const uint8_t *data);

/** Returns a channel's current state and optional stream (0 when not assigned). */
XCAPI_LOCAL(xErrno)
xRtcDcChannelState(xRtcDcManager mgr, uint64_t channel_id, xRtcDcState *state, uint16_t *stream,
                   bool *has_stream);

/** Returns queued plus SCTP-held application bytes, and the unsent application count. */
XCAPI_LOCAL(xErrno)
xRtcDcGetBuffered(xRtcDcManager mgr, uint64_t channel_id, size_t *bytes, size_t *messages);

/** Finish each remaining channel with the association's result.
 * Previously committed channel events retain their original result. */
XCAPI_LOCAL(xErrno) xRtcDcClose(xRtcDcManager mgr, xErrno cause);

/** Releases the manager and all pending queues. */
XCAPI_LOCAL(void) xRtcDcDestroy(xRtcDcManager mgr);

#endif /* XRTC_DATACHANNEL_DATACHANNEL_PRIVATE_H */
