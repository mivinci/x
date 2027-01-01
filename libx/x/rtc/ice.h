/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_ICE_H
#define XRTC_ICE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

/**
 * Single-component UDP ICE, driven by the caller. Serialize all calls on an
 * instance. now_ns is a nondecreasing monotonic timestamp in nanoseconds,
 * including zero. Inputs are borrowed only for the duration of a call.
 * All output is polled, so a call cannot reenter the application.
 */
XDEF_HANDLE(xRtcIceTransport);

#define XRTC_ICE_SEED_SIZE           32
#define XRTC_ICE_CREDENTIAL_MAX      256
#define XRTC_ICE_FOUNDATION_MAX      32
#define XRTC_ICE_HINT_PORT_MIN       1024
#define XRTC_ICE_PREDICTED_PORTS_MAX 10
#define XRTC_ICE_BIRTHDAY_MAX        512
#define XRTC_ICE_BIRTHDAY_INLINE_MAX 32

XDEF_ENUM(xRtcIceRole){
  xRtcIceRole_Controlling,
  xRtcIceRole_Controlled,
};

XDEF_ENUM(xRtcIcePolicy){
  xRtcIcePolicy_All,
  xRtcIcePolicy_DirectOnly,
  xRtcIcePolicy_RelayOnly,
};

XDEF_ENUM(xRtcIceState){
  xRtcIceState_New,       xRtcIceState_Checking, xRtcIceState_Connected,
  xRtcIceState_Completed, xRtcIceState_Failed,   xRtcIceState_Closed,
};

XDEF_ENUM(xRtcIceCandidateType){
  xRtcIceCandidateType_Host, xRtcIceCandidateType_ServerReflexive,
  xRtcIceCandidateType_PeerReflexive, xRtcIceCandidateType_Relay,
  /** An unverified port prediction. related identifies the observed mapping. */
  xRtcIceCandidateType_PredictedPort,
  /* Value 5 is reserved for a retired native signaling extension. */
};

/** IP octets in wire order. Port and IPv6 scope are in host order. */
XDEF_STRUCT(xRtcAddress) {
  uint8_t  family; /**< 4 or 6 */
  uint8_t  ip[16];
  uint16_t port;
  uint32_t scope;
};

XDEF_STRUCT(xRtcIceCandidate) {
  xRtcAddress          address;
  xRtcAddress          related;
  xRtcIceCandidateType type;
  uint32_t             priority;
  char                 foundation[XRTC_ICE_FOUNDATION_MAX + 1];
};

XDEF_ENUM(xRtcIceSignalKind){
  xRtcIceSignalKind_Credentials,
  xRtcIceSignalKind_Candidate,
  xRtcIceSignalKind_End,
  xRtcIceSignalKind_Birthday,
};

/** A proposal tied to a server-reflexive address from this generation.
 * count is the original budget (1..32). Only varying mappings include
 * count distinct ports in 1024..65535. With a full prefix, extended_limit
 * can raise the total to 33..512. The stable peer samples the extra ports
 * locally from the same range.
 * Zero-initialize before filling. Forward the complete value before End. */
XDEF_STRUCT(xRtcIceBirthday) {
  xRtcAddress address;
  uint8_t     count;
  bool        varies;
  uint16_t    ports[XRTC_ICE_BIRTHDAY_INLINE_MAX];
  uint16_t    extended_limit; /**< Zero uses count. Fits the original tail padding. */
};

/** Return the total proposed budget, or zero for missing or inconsistent counts. */
XCAPI_INLINE(uint32_t) xRtcIceBirthdayLimit(const xRtcIceBirthday *offer) {
  if (!offer || !offer->count || offer->count > XRTC_ICE_BIRTHDAY_INLINE_MAX) return 0;
  if (!offer->extended_limit) return offer->count;
  if (offer->count != XRTC_ICE_BIRTHDAY_INLINE_MAX || offer->extended_limit <= offer->count ||
      offer->extended_limit > XRTC_ICE_BIRTHDAY_MAX)
    return 0;
  return offer->extended_limit;
}

/** Check the budget and inline ports independently of the observed IP address.
 * A stable mapping carries only a budget. A varying mapping proposes distinct
 * ports other than the observed one. */
XCAPI_INLINE(bool) xRtcIceBirthdayPortsValid(const xRtcIceBirthday *offer) {
  if (!xRtcIceBirthdayLimit(offer)) return false;
  for (unsigned i = 0; i < offer->count; ++i) {
    uint16_t port = offer->ports[i];
    if (!offer->varies) {
      if (port) return false;
      continue;
    }
    if (port < XRTC_ICE_HINT_PORT_MIN || port == offer->address.port) return false;
    for (unsigned j = 0; j < i; ++j)
      if (offer->ports[j] == port) return false;
  }
  return true;
}

/** Self-contained signaling value. Every signal names the sender's ufrag. */
XDEF_STRUCT(xRtcIceSignal) {
  xRtcIceSignalKind kind;
  char              ufrag[XRTC_ICE_CREDENTIAL_MAX + 1];
  char              password[XRTC_ICE_CREDENTIAL_MAX + 1]; /**< Credentials only. */
  /* Preserve the original candidate offset and signal size. */
#if defined(__GNUC__) && !defined(__cplusplus) && __STDC_VERSION__ < 201112L
  __extension__
#endif
    union {
    xRtcIceCandidate candidate; /**< Candidate only. */
    xRtcIceBirthday  birthday;  /**< Birthday only. */
  };
};

/** Zero fields select the documented defaults. */
XDEF_STRUCT(xRtcIceConfig) {
  uint32_t      gather_timeout_ms; /**< 5000, independent of connectivity checks. */
  uint32_t      check_timeout_ms;  /**< 39500, starts with remote credentials. */
  uint32_t      max_pairs;         /**< Zero allows 100 pairs plus negotiated birthday checks. */
  uint32_t      max_datagram_size; /**< 1200, may be raised to 65507. */
  uint32_t      queue_capacity;    /**< 64 complete datagrams in each direction. */
  xRtcIcePolicy policy;
  uint32_t      max_receive_size; /**< Incoming limit, defaults to max_datagram_size. */
};

/** IPv4 port predictions sent and accepted per generation on existing sockets.
 * Zero disables prediction independently of the birthday budget. */
XDEF_STRUCT(xRtcIcePortStrategy) {
  uint32_t predicted; /**< Up to XRTC_ICE_PREDICTED_PORTS_MAX with consistent mapping changes. */
  uint32_t reserved;  /**< Preserves the original ABI. Set to zero. */
};

/** A dedicated, already bound UDP socket or established TCP/TLS stream.
 * The host maps endpoint to that transport, forwards all incoming bytes
 * with the server address as source and owns partial stream writes. */
XDEF_STRUCT(xRtcIceRelay) {
  uint64_t    generation;
  uint32_t    endpoint;
  xRtcAddress server;
  bool        stream;
  char        username[XRTC_ICE_CREDENTIAL_MAX + 1];
  char        password[XRTC_ICE_CREDENTIAL_MAX + 1];
};

XDEF_STRUCT(xRtcIcePath) {
  uint64_t         generation;
  uint32_t         endpoint;
  xRtcIceCandidate local;
  xRtcIceCandidate remote;
  size_t           max_datagram_size;
};

/** Observations from distinct STUN servers on the same local endpoint. */
XDEF_ENUM(xRtcIceMapping){
  xRtcIceMapping_Unknown,
  xRtcIceMapping_Consistent,
  xRtcIceMapping_Varies,
};

XDEF_STRUCT(xRtcIceStats) {
  xRtcIceState   state;
  xRtcIceRole    role;
  uint64_t       generation;
  uint32_t       local_candidates;
  uint32_t       remote_candidates;
  uint32_t       pairs;
  uint32_t       in_progress;
  uint32_t       checks_sent;
  uint32_t       retransmissions;
  uint32_t       mappings;
  bool           gathering_done;
  bool           remote_done;
  bool           write_blocked; /**< Selected endpoint is waiting for Writable or EndpointClosed. */
  xRtcIceMapping mapping;
  uint32_t       consent_requests;
  uint32_t       consent_responses;
  uint32_t       turn_refreshes;
  uint64_t       last_consent_lost; /**< Generation that last lost consent, zero if none. */
};

/** Endpoint IDs are nonzero and scoped to one local generation. */
XDEF_ENUM(xRtcIceInputKind){
  xRtcIceInputKind_Endpoint,   /**< A bound UDP endpoint and its local address. */
  xRtcIceInputKind_StunServer, /**< A resolved STUN server, paired with every compatible endpoint.
                                */
  xRtcIceInputKind_GatherDone, /**< All external gathering inputs have been supplied. */
  xRtcIceInputKind_Writable,   /**< Retry an endpoint previously blocked by Again. */
  xRtcIceInputKind_EndpointClosed,
  /** A fresh IPv4 UDP endpoint bound on the requested local interface. */
  xRtcIceInputKind_BirthdayEndpoint,
};

XDEF_STRUCT(xRtcIceInput) {
  xRtcIceInputKind kind;
  uint64_t         generation;
  uint32_t         endpoint;
  xRtcAddress      address;
};

XDEF_ENUM(xRtcIceEventKind){
  xRtcIceEventKind_Gather,
  xRtcIceEventKind_Signal,
  xRtcIceEventKind_State,
  xRtcIceEventKind_Selected,
  xRtcIceEventKind_Release,
  xRtcIceEventKind_Writable,
  /** Request one batch of up to bind_count sockets on the interface of endpoint.
   * A generation can issue multiple batches. */
  xRtcIceEventKind_BindBirthday,
};

/** Owned by value. Release returns a logical endpoint to the host. */
XDEF_STRUCT(xRtcIceEvent) {
  xRtcIceEventKind kind;
  uint64_t         generation;
  uint32_t         endpoint;
  xRtcIceState     state;
  xErrno           error;
  xRtcIceSignal    signal;
#if defined(__GNUC__) && !defined(__cplusplus) && __STDC_VERSION__ < 201112L
  __extension__
#endif
    union {
    xRtcIcePath path;       /**< Selected only. */
    uint32_t    bind_count; /**< BindBirthday only. */
  };
};

XDEF_STRUCT(xRtcIceWrite) {
  uint64_t       id;
  uint64_t       generation;
  uint32_t       endpoint;
  xRtcAddress    destination;
  const uint8_t *data;
  size_t         size;
};

XDEF_STRUCT(xRtcIceDatagram) {
  const uint8_t *data;
  size_t         size;
};

/** Creates an idle instance. Passing NULL for config selects all defaults. */
XCAPI(xErrno) xRtcIceCreate(const xRtcIceConfig *config, xRtcIceTransport *out);

/** Set the prediction limit before the first Start. It applies to restarts.
 * Defaults to zero. RelayOnly rejects nonzero limits. Predictions share the
 * normal checklist, authentication, pacing and connection deadline. */
XCAPI(xErrno)
xRtcIceSetPortStrategy(xRtcIceTransport ice, const xRtcIcePortStrategy *strategy);

/** Set the per-generation birthday budget (0..512) before the first Start. Zero (the
 * default) disables it. Both peers must opt in. RelayOnly rejects nonzero values.
 * A nonzero max_pairs caps the entire checklist, including birthday checks.
 * After ordinary checks and optional predictions get their first attempts,
 * the varying peer requests sockets in batches of at most four. Each
 * BindBirthday allows bind_count BirthdayEndpoint inputs with fresh IDs
 * and ports on that interface, even after GatherDone. A partial batch works
 * immediately and pauses further requests until the host supplies the rest.
 * Validation of any path cancels outstanding requests. The host owns each
 * socket and closes it on rejection or Release. */
XCAPI(xErrno) xRtcIceSetBirthdayLimit(xRtcIceTransport ice, uint32_t limit);

/** Preview the local credentials for SDP without starting gathering or any timers.
 * Commit the same seed exactly once with xRtcIceStart. */
XCAPI(xErrno) xRtcIcePrepareCredentials(const uint8_t seed[XRTC_ICE_SEED_SIZE], xRtcIceSignal *out);

/**
 * Start gathering. Supply a fresh cryptographically random seed for every
 * generation. Only tests may use fixed seeds. On restart the previous path
 * stays usable until replacement or consent expiry. Poll for Gather, local
 * credentials and candidates. The host owns its sockets throughout.
 */
XCAPI(xErrno) xRtcIceStart(xRtcIceTransport ice, uint64_t now_ns, xRtcIceRole role,
                           const uint8_t seed[XRTC_ICE_SEED_SIZE]);
/** Withdraw an unselected generation. Preserve the previous authorized path,
 * discard outstanding signals for the withdrawn round and return its endpoints. */
XCAPI(xErrno) xRtcIceRollback(xRtcIceTransport ice, uint64_t now_ns, uint64_t generation);
XCAPI(xErrno) xRtcIceHandleEvent(xRtcIceTransport ice, uint64_t now_ns, const xRtcIceInput *input);
/** Add a TURN endpoint before GatherDone. Copies credentials and starts Allocate. */
XCAPI(xErrno) xRtcIceAddRelay(xRtcIceTransport ice, uint64_t now_ns, const xRtcIceRelay *relay);
/** Apply credentials before candidates. Stale credentials never replace a running generation. */
XCAPI(xErrno) xRtcIceApplyRemoteSignal(xRtcIceTransport ice, uint64_t now_ns,
                                       const xRtcIceSignal *signal);
/** Feed a complete network datagram. Invalid or unsolicited packets are silently discarded. */
XCAPI(xErrno) xRtcIceHandleRead(xRtcIceTransport ice, uint64_t now_ns, uint64_t generation,
                                uint32_t endpoint, const xRtcAddress *source, const uint8_t *data,
                                size_t size);
/** Copy an entire application datagram. Again leaves it with the caller. Empty messages are valid.
 */
XCAPI(xErrno) xRtcIceHandleWrite(xRtcIceTransport ice, uint64_t now_ns, const uint8_t *data,
                                 size_t size);

/**
 * Poll functions return Again when there is no output of that kind.
 * After a successful PollWrite, the next mutating call must report its id.
 * The data is borrowed until that call. Copy it before asynchronous submission.
 */
XCAPI(xErrno) xRtcIcePollWrite(xRtcIceTransport ice, uint64_t now_ns, xRtcIceWrite *out);
/** Ok commits once. Again retains the packet until Writable. Any other result ends this attempt. */
XCAPI(xErrno) xRtcIceHandleWriteResult(xRtcIceTransport ice, uint64_t now_ns, uint64_t id,
                                       xErrno result);
XCAPI(xErrno) xRtcIcePollEvent(xRtcIceTransport ice, xRtcIceEvent *out);
/** Transfers a datagram that can outlive the transport. Release it exactly once. */
XCAPI(xErrno) xRtcIcePollRead(xRtcIceTransport ice, xRtcIceDatagram *out);
XCAPI(void)   xRtcIceDatagramRelease(xRtcIceDatagram *datagram);

/** Drain ready outputs first. Schedule the returned absolute deadline on the host clock. */
XCAPI(xErrno) xRtcIcePollTimeout(xRtcIceTransport ice, uint64_t *deadline_ns);
XCAPI(xErrno) xRtcIceHandleTimeout(xRtcIceTransport ice, uint64_t now_ns);
XCAPI(xErrno) xRtcIceGetStats(xRtcIceTransport ice, xRtcIceStats *out);
XCAPI(xErrno) xRtcIceGetSelectedPath(xRtcIceTransport ice, xRtcIcePath *out);
/** Idempotent close drops pending data. Drain PollWrite and PollEvent for
 * TURN deallocation and endpoint Release events. A blocked final write
 * accepts Writable or EndpointClosed even after close. */
XCAPI(xErrno) xRtcIceClose(xRtcIceTransport ice);
/** Releases all internal resources. The caller always closes its own endpoints. */
XCAPI(void) xRtcIceDestroy(xRtcIceTransport ice);

#endif /* XRTC_ICE_H */
