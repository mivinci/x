/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_SDP_PRIVATE_H
#define XRTC_SDP_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/rtc/ice.h>

/**
 * C99 Sans-I/O WebRTC DataChannel SDP codec.
 *
 * Inputs are borrowed only for the duration of a call. Parsed descriptions own
 * their candidate array and must be released with xRtcSdpDestroy. Rendered SDP
 * is transferred as xRtcSdpText and released with xRtcSdpTextRelease. Standalone
 * candidate rendering writes into a caller buffer and never allocates.
 *
 * A session has one UDP/DTLS/SCTP DataChannel section and a SHA-256 fingerprint.
 * Unsupported candidates are skipped in a description and reported individually
 * by xRtcSdpParseCandidate. This module performs no I/O, DNS lookup, system-time
 * query, event-loop access or platform network parsing.
 */

#define XRTC_SDP_FINGERPRINT_SIZE         32
#define XRTC_SDP_MID_MAX                  256
#define XRTC_SDP_TLS_ID_MIN               20
#define XRTC_SDP_TLS_ID_MAX               255
#define XRTC_SDP_MAX_MESSAGE_SIZE_DEFAULT UINT32_C(65536)
#define XRTC_SDP_SCTP_PORT_DEFAULT        5000
#define XRTC_SDP_MAX_CANDIDATES           512
#define XRTC_SDP_CANDIDATE_MAX_SIZE       1024
#define XRTC_SDP_MAX_SIZE                 65536

XDEF_ENUM(xRtcSdpType){
  xRtcSdpType_Offer,
  xRtcSdpType_Answer,
};

XDEF_ENUM(xRtcSdpSetup){
  xRtcSdpSetup_Actpass,
  xRtcSdpSetup_Active,
  xRtcSdpSetup_Passive,
};

/** Negotiated DTLS role after combining the two setup attributes. */
XDEF_ENUM(xRtcSdpDtlsRole){
  xRtcSdpDtlsRole_Unresolved,
  xRtcSdpDtlsRole_Client,
  xRtcSdpDtlsRole_Server,
};

/** SHA-256 certificate fingerprint. */
XDEF_STRUCT(xRtcSdpFingerprint) {
  uint8_t digest[XRTC_SDP_FINGERPRINT_SIZE];
};

// Extensions on a real srflx candidate. An implementation that ignores them
// sees only the address observed by STUN, never an unverified port.
XDEF_STRUCT(xRtcSdpPortHints) {
  uint16_t        predicted[XRTC_ICE_PREDICTED_PORTS_MAX];
  uint8_t         predicted_count;
  xRtcIceBirthday birthday;
};

/**
 * One candidate line. candidate.foundation, address and related use the same
 * xRtcIceCandidate layout consumed by xice. A host candidate has related.family
 * zero. For non-host candidates related is a complete address, including the
 * privacy forms 0.0.0.0 and :: with port 9 or 0.
 */
XDEF_STRUCT(xRtcSdpCandidate) {
  xRtcIceCandidate candidate;
  uint16_t         component; /**< Always 1 for this single-component DataChannel transport. */
  char             ufrag[XRTC_ICE_CREDENTIAL_MAX + 1]; /**< Optional, empty when absent. */
  uint32_t         generation;                         /**< Valid when has_generation is true. */
  uint32_t         network_cost;                       /**< Valid when has_network_cost is true. */
  bool             has_generation;
  bool             has_network_cost;
  xRtcSdpPortHints ports;
};

static inline bool sdpHasPortHints(const xRtcSdpCandidate *candidate) {
  return candidate->ports.predicted_count || candidate->ports.birthday.count ||
         candidate->ports.birthday.extended_limit;
}

XDEF_STRUCT(xRtcSdpDescription) {
  xRtcSdpType  type;
  xRtcSdpSetup setup;
  bool         trickle;
  bool         end_of_candidates;
  bool     has_max_message_size; /**< False means the peer omitted it; effective size is 65536. */
  uint16_t sctp_port;
  uint32_t max_message_size; /**< Effective value; zero means unlimited when present. */
  char     ice_ufrag[XRTC_ICE_CREDENTIAL_MAX + 1];
  char     ice_pwd[XRTC_ICE_CREDENTIAL_MAX + 1];
  char     mid[XRTC_SDP_MID_MAX + 1];
  char     tls_id[XRTC_SDP_TLS_ID_MAX + 1]; /**< Optional; empty when absent. */
  xRtcSdpFingerprint fingerprint;
  xRtcSdpCandidate  *candidates;
  size_t             candidate_count;
  size_t             candidate_capacity;
};

/** Input for rendering a complete DataChannel offer or answer. */
XDEF_STRUCT(xRtcSdpConfig) {
  uint64_t                session_id;
  uint64_t                session_version;
  xRtcSdpType             type;
  xRtcSdpSetup            setup;
  xRtcSdpFingerprint      fingerprint;
  const xRtcSdpCandidate *candidates;
  size_t                  candidate_count;
  uint16_t                sctp_port; /**< 0 selects XRTC_SDP_SCTP_PORT_DEFAULT. */
  uint32_t max_message_size;         /**< Emitted when nonzero or has_max_message_size is true. */
  bool     has_max_message_size;     /**< Emit zero for unlimited when true. */
  char     ice_ufrag[XRTC_ICE_CREDENTIAL_MAX + 1];
  char     ice_pwd[XRTC_ICE_CREDENTIAL_MAX + 1];
  char     mid[XRTC_SDP_MID_MAX + 1];
  char     tls_id[XRTC_SDP_TLS_ID_MAX + 1]; /**< Optional; empty omits a=tls-id. */
  bool     trickle;
  bool     end_of_candidates;
};

/** Owned NUL-terminated SDP text. size excludes the terminator. */
XDEF_STRUCT(xRtcSdpText) {
  char  *data;
  size_t size;
};

/**
 * Parses a complete DataChannel SDP. Offers require setup:actpass; answers
 * require setup:active or setup:passive. Credentials may be session-level and
 * overridden at media level, as may setup, fingerprint and optional tls-id.
 * Missing max-message-size defaults to 65536. Zero means unlimited. A remote
 * description limits local sends, subject to the local implementation limit.
 * Apply a candidate with its explicit ufrag or the description's if absent.
 *
 * On any error *out is zeroed and owns no allocation. On success release it
 * with xRtcSdpDestroy.
 */
XCAPI_LOCAL(xErrno)
xRtcSdpParse(const char *sdp, size_t size, xRtcSdpType type, xRtcSdpDescription *out);
XCAPI_LOCAL(void) xRtcSdpDestroy(xRtcSdpDescription *description);

/**
 * Renders one complete DataChannel SDP. Candidate lines retain their input
 * order and a=end-of-candidates follows them when requested. max-message-size is
 * omitted unless nonzero or has_max_message_size requests an explicit value.
 * The returned text is owned by the caller until xRtcSdpTextRelease.
 */
XCAPI_LOCAL(xErrno) xRtcSdpRender(const xRtcSdpConfig *config, xRtcSdpText *out);
XCAPI_LOCAL(void) xRtcSdpTextRelease(xRtcSdpText *text);

/**
 * Parses one candidate as an a=candidate line, candidate attribute, or bare
 * candidate body. Surrounding ASCII whitespace and one trailing CRLF/LF are
 * accepted. Numeric IPv4/IPv6 only; FQDNs are not resolved.
 *
 * xErrno_NotSupported is returned for a non-UDP transport, component != 1,
 * an unknown candidate type or an FQDN candidate.
 */
XCAPI_LOCAL(xErrno) xRtcSdpParseCandidate(const char *line, size_t size, xRtcSdpCandidate *out);

/**
 * Renders a complete candidate line with CRLF and reports the byte length excluding
 * the NUL terminator in *needed. If capacity cannot hold the line and NUL,
 * xErrno_Busy is returned with *needed set and out untouched. Invalid candidate
 * state returns xErrno_InvalidArg and leaves out untouched.
 */
XCAPI_LOCAL(xErrno)
xRtcSdpRenderCandidate(const xRtcSdpCandidate *candidate, char *out, size_t capacity,
                       size_t *needed);

/**
 * Resolves DTLS client/server roles from local and remote setup attributes.
 * Both actpass leaves the role unresolved. Conflicting active/active or
 * passive/passive combinations return xErrno_NotSupported.
 */
XCAPI_LOCAL(xErrno)
xRtcSdpResolveRole(xRtcSdpSetup local_setup, xRtcSdpSetup remote_setup, xRtcSdpDtlsRole *out);

#endif /* XRTC_SDP_PRIVATE_H */
