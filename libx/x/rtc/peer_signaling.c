/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "peer_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/crypto/hmac_sha256.h>

#include "ice/candidate_private.h"

static void peerFreeRound(PeerRound *round) {
  if (!round) return;
  xRtcSdpTextRelease(&round->draft);
  xRtcSdpDestroy(&round->remote);
  free(round->candidates);
  free(round);
}

void peerFreeSignaling(PeerSignaling *signaling) {
  peerFreeRound(signaling->pending);
  peerFreeRound(signaling->switching);
  peerFreeRound(signaling->active);
  while (signaling->early) {
    PeerTrickle *item = signaling->early;
    signaling->early  = item->next;
    free(item);
  }
}

// Stable describes SDP only. A committed pair of descriptions still owns
// its ICE checks until nomination or fallback, so a new offer must wait.
static bool canOffer(const RtcPeer *peer) {
  return peer->stats.state.signaling == xRtcSignalingState_Stable && !peer->signaling.switching &&
         (peer->signaling.active || xRtcDcActiveCount(peer->association.channels));
}

bool peerNeedsNegotiation(const RtcPeer *peer) {
  return canOffer(peer) && (peer->signaling.restart || !peer->signaling.active);
}

void peerChannelsChanged(RtcPeer *peer) {
  PeerSignaling *signaling = &peer->signaling;
  if (signaling->active || signaling->switching ||
      peer->stats.state.signaling != xRtcSignalingState_Stable)
    return;
  if (!xRtcDcActiveCount(peer->association.channels)) {
    peerFreeRound(signaling->pending);
    signaling->pending = NULL;
  }
  if (peer->stats.state.negotiation_needed != peerNeedsNegotiation(peer)) peerChanged(peer);
}

static xErrno derive(const uint8_t *seed, const char *label, uint8_t *out) {
  return xHmacSha256(seed, XRTC_PEER_SEED_SIZE, (const uint8_t *)label, strlen(label), out);
}

static xErrno prepareIdentity(RtcPeer *peer, PeerRound *round, const uint8_t *seed) {
  if (!peer->dtls) {
    xRtcDtlsConfig config = {.role                 = xRtcDtlsRole_Server,
                             .max_datagram_size    = peer->config.ice.max_datagram_size,
                             .handshake_timeout_ms = peer->config.handshake_timeout_ms};
    xErrno         err    = xRtcDtlsCreate(&config, peer->now, &peer->dtls);
    if (err) return err;
  }
  xRtcDtlsFingerprint fp;
  xErrno              err = xRtcDtlsLocalFingerprint(peer->dtls, &fp);
  if (err) return err;
  memcpy(round->local.fingerprint.digest, fp.digest, sizeof(fp.digest));
  uint8_t identity[32];
  err = derive(seed, "rtc/sdp", identity);
  if (err) return err;
  if (!peer->signaling.session_id) {
    // Leave room for signaling transports that encode identifiers as JS numbers.
    for (size_t i = 0; i < 6; ++i)
      peer->signaling.session_id = (peer->signaling.session_id << 8) | identity[i];
    peer->signaling.session_id |= 1;
    peer->signaling.next_negotiation = peer->signaling.session_id;
  }
  round->local.session_id      = peer->signaling.session_id;
  round->local.session_version = ++peer->signaling.session_version;
  if (!round->has_remote) round->negotiation = ++peer->signaling.next_negotiation;

  const PeerRound *old = peer->signaling.active;
  bool             new_identity =
    round->has_remote && old &&
    (strcmp(old->remote.tls_id, round->remote.tls_id) ||
     memcmp(&old->remote.fingerprint, &round->remote.fingerprint, sizeof(old->remote.fingerprint)));
  if (old && !new_identity) {
    strcpy(round->local.tls_id, old->local.tls_id);
  } else {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; ++i) {
      round->local.tls_id[2 * i]     = hex[identity[i + 8] >> 4];
      round->local.tls_id[2 * i + 1] = hex[identity[i + 8] & 15];
    }
  }
  return derive(seed, "rtc/sctp", round->seed);
}

static xErrno prepareIce(RtcPeer *peer, PeerRound *round, const uint8_t *seed) {
  const PeerRound *old = peer->signaling.active;
  round->new_ice =
    !old || (round->has_remote ? strcmp(old->remote.ice_ufrag, round->remote.ice_ufrag) != 0
                               : peer->signaling.restart);
  round->restart_requested = peer->signaling.restart && round->new_ice;
  if (round->new_ice) {
    xRtcIceSignal credentials;
    xErrno        err = derive(seed, "rtc/ice", round->ice_seed);
    if (!err) err = xRtcIcePrepareCredentials(round->ice_seed, &credentials);
    if (err) return err;
    if (old && !strcmp(credentials.ufrag, old->local.ice_ufrag)) return xErrno_InvalidArg;
    strcpy(round->local.ice_ufrag, credentials.ufrag);
    strcpy(round->local.ice_pwd, credentials.password);
    return xErrno_Ok;
  }
  round->generation = old->generation;
  strcpy(round->local.ice_ufrag, old->local.ice_ufrag);
  strcpy(round->local.ice_pwd, old->local.ice_pwd);
  round->local.end_of_candidates = old->local.end_of_candidates;
  if (old->local.candidate_count) {
    size_t size       = old->local.candidate_count * sizeof(*round->candidates);
    round->candidates = malloc(size);
    if (!round->candidates) return xErrno_NoMemory;
    memcpy(round->candidates, old->candidates, size);
    round->capacity = round->local.candidate_count = old->local.candidate_count;
    round->local.candidates                        = round->candidates;
  }
  return xErrno_Ok;
}

static xErrno prepare(RtcPeer *peer, const uint8_t *seed) {
  if (peer->stats.state.signaling != xRtcSignalingState_HaveRemoteOffer && !canOffer(peer))
    return xErrno_InvalidState;
  if (peer->signaling.pending && peer->signaling.pending->draft.data) return xErrno_Ok;
  if (!seed) return xErrno_InvalidArg;
  PeerRound *round = peer->signaling.pending;
  if (!round) {
    round = calloc(1, sizeof(*round));
    if (!round) return xErrno_NoMemory;
    peer->signaling.pending = round;
  }

  xRtcSdpConfig *local = &round->local;
  local->type          = round->has_remote ? xRtcSdpType_Answer : xRtcSdpType_Offer;
  local->setup         = xRtcSdpSetup_Actpass;
  if (round->has_remote) {
    local->setup = peer->signaling.active && peer->role == xRtcDtlsRole_Server
                     ? xRtcSdpSetup_Passive
                     : xRtcSdpSetup_Active;
    strcpy(local->mid, round->remote.mid);
  } else {
    strcpy(local->mid, peer->signaling.active ? peer->signaling.active->local.mid : "0");
  }
  local->sctp_port            = peer->config.sctp_port;
  local->trickle              = peer->config.signaling == xRtcSignalingMode_Trickle;
  local->has_max_message_size = true;
  local->max_message_size     = peer->config.max_message_size;
  if (local->max_message_size > peer->config.max_incoming_bytes)
    local->max_message_size = peer->config.max_incoming_bytes;
  xErrno err = prepareIdentity(peer, round, seed);
  if (!err) err = prepareIce(peer, round, seed);
  if (!err) err = xRtcSdpRender(local, &round->draft);
  if (err) {
    free(round->candidates);
    round->candidates = NULL;
    round->capacity   = 0;
    round->local      = (xRtcSdpConfig){0};
  }
  return err;
}

static xRtcSignal signalFor(const PeerRound *round, xRtcSignalKind kind) {
  xRtcSignal signal = {.kind = kind, .negotiation = round->negotiation};
  strcpy(signal.mid, round->local.mid);
  strcpy(signal.ufrag, round->local.ice_ufrag);
  return signal;
}

static xErrno description(const PeerRound *round, xRtcSignal *out) {
  char *copy = malloc(round->draft.size + 1);
  if (!copy) return xErrno_NoMemory;
  memcpy(copy, round->draft.data, round->draft.size + 1);
  *out      = signalFor(round, round->local.type == xRtcSdpType_Offer ? xRtcSignalKind_Offer
                                                                      : xRtcSignalKind_Answer);
  out->data = copy;
  out->size = round->draft.size;
  return xErrno_Ok;
}

xErrno xRtcPeerCreateDescription(xRtcPeerConnection handle, uint64_t now, const uint8_t *seed,
                                 xRtcSignal *out) {
  RtcPeer *peer = handle;
  if (!out) return xErrno_InvalidArg;
  *out       = (xRtcSignal){0};
  xErrno err = peerEnter(peer, now);
  if (!err) err = prepare(peer, seed);
  return err ? err : description(peer->signaling.pending, out);
}

static bool matches(const PeerRound *round, const xRtcSignal *draft) {
  if (!round || !round->draft.data || !draft->data || draft->size != round->draft.size ||
      draft->negotiation != round->negotiation || draft->mline_index)
    return false;
  xRtcSignalKind kind = round->has_remote ? xRtcSignalKind_Answer : xRtcSignalKind_Offer;
  return draft->kind == kind && !memcmp(draft->data, round->draft.data, draft->size) &&
         !strncmp(draft->mid, round->local.mid, sizeof(draft->mid)) &&
         !strncmp(draft->ufrag, round->local.ice_ufrag, sizeof(draft->ufrag));
}

static xErrno publishDescription(RtcPeer *peer, PeerRound *round) {
  if (round->published) return xErrno_Ok;
  if (!round->local.trickle) {
    if (!round->local.end_of_candidates) return xErrno_Ok;
    xRtcSdpText complete;
    xErrno      err = xRtcSdpRender(&round->local, &complete);
    if (err) return err;
    xRtcSdpTextRelease(&round->draft);
    round->draft = complete;
  }
  xRtcPeerEvent event = {.kind = xRtcPeerEventKind_Signal, .generation = round->generation};
  xErrno        err   = description(round, &event.signal);
  if (!err) err = peerEmit(peer, &event);
  if (err) {
    xRtcSignalRelease(&event.signal);
    return err;
  }
  round->published = true;
  xRtcSdpTextRelease(&round->draft);
  return xErrno_Ok;
}

static xErrno addLocalCandidate(PeerRound *round, const xRtcIceCandidate *value) {
  if (round->local.candidate_count >= XRTC_SDP_MAX_CANDIDATES) return xErrno_Busy;
  if (round->capacity == round->local.candidate_count) {
    size_t            capacity = round->capacity ? 2 * round->capacity : 4;
    xRtcSdpCandidate *items    = realloc(round->candidates, capacity * sizeof(*items));
    if (!items) return xErrno_NoMemory;
    round->capacity         = capacity;
    round->local.candidates = round->candidates = items;
  }
  xRtcSdpCandidate *candidate = round->candidates + round->local.candidate_count++;
  *candidate                  = (xRtcSdpCandidate){.component = 1, .candidate = *value};
  strcpy(candidate->ufrag, round->local.ice_ufrag);
  return xErrno_Ok;
}

static void addLocalHint(PeerRound *round, const xRtcIceSignal *signal) {
  bool               birthday = signal->kind == xRtcIceSignalKind_Birthday;
  const xRtcAddress *address  = birthday ? &signal->birthday.address : &signal->candidate.related;
  for (size_t i = 0; i < round->local.candidate_count; ++i) {
    xRtcSdpCandidate *base = &round->candidates[i];
    if (base->candidate.type != xRtcIceCandidateType_ServerReflexive ||
        !iceSameAddress(&base->candidate.address, address))
      continue;
    xRtcSdpPortHints *ports = &base->ports;
    if (birthday)
      ports->birthday = signal->birthday;
    else if (ports->predicted_count < XRTC_ICE_PREDICTED_PORTS_MAX)
      ports->predicted[ports->predicted_count++] = signal->candidate.address.port;
    return;
  }
}

static xErrno trickle(RtcPeer *peer, const PeerRound *round, const xRtcSdpCandidate *value) {
  xRtcPeerEvent out = {.kind = xRtcPeerEventKind_Signal, .generation = round->generation};
  out.signal = signalFor(round, value ? xRtcSignalKind_Candidate : xRtcSignalKind_EndOfCandidates);
  if (value) {
    char   line[XRTC_SDP_CANDIDATE_MAX_SIZE + 1];
    size_t len;
    xErrno err = xRtcSdpRenderCandidate(value, line, sizeof(line), &len);
    if (err) return err;
    // Browser signaling uses "candidate:..." without the SDP prefix or CRLF.
    char *candidate = malloc(len - 4 + 1);
    if (!candidate) return xErrno_NoMemory;
    memcpy(candidate, line + 2, len - 4);
    candidate[len - 4] = 0;
    out.signal.data    = candidate;
    out.signal.size    = len - 4;
  }
  xErrno err = peerEmit(peer, &out);
  if (err) xRtcSignalRelease(&out.signal);
  return err;
}

xErrno peerLocalCandidate(RtcPeer *peer, const xRtcIceEvent *event) {
  PeerRound *round = peer->signaling.pending;
  if (!round || !round->committed || round->generation != event->generation)
    round = peer->signaling.switching ? peer->signaling.switching : peer->signaling.active;
  if (!round || round->generation != event->generation || round->local.end_of_candidates ||
      event->signal.kind == xRtcIceSignalKind_Credentials)
    return xErrno_Ok;
  if (event->signal.kind == xRtcIceSignalKind_Birthday ||
      (event->signal.kind == xRtcIceSignalKind_Candidate &&
       icePortHint(event->signal.candidate.type))) {
    addLocalHint(round, &event->signal);
    return xErrno_Ok;
  }
  if (event->signal.kind == xRtcIceSignalKind_Candidate) {
    const xRtcIceCandidate *candidate = &event->signal.candidate;
    xErrno                  err       = addLocalCandidate(round, candidate);
    if (err || !round->local.trickle) return err;
    return trickle(peer, round, &round->candidates[round->local.candidate_count - 1]);
  }

  round->local.end_of_candidates   = true;
  peer->stats.state.gathering_done = true;
  peerChanged(peer);
  if (!round->local.trickle) return publishDescription(peer, round);
  // Keep the first srflx publication immediate. Trickle at most one update
  // per observed address with its complete set of optional ports before End.
  for (size_t i = 0; i < round->local.candidate_count && peer->event_count < RTC_EVENT_LIMIT - 1;
       ++i) {
    if (!sdpHasPortHints(&round->candidates[i])) continue;
    xErrno err = trickle(peer, round, &round->candidates[i]);
    if (err) return err;
  }
  return trickle(peer, round, NULL);
}

static bool retired(const RtcPeer *peer, const char *ufrag) {
  for (size_t i = 0; i < RTC_OLD_UFRAGS; ++i)
    if (peer->signaling.retired[i][0] && !strcmp(ufrag, peer->signaling.retired[i])) return true;
  return false;
}

static void retire(RtcPeer *peer, const PeerRound *round) {
  if (!round || !round->has_remote) return;
  strcpy(peer->signaling.retired[peer->signaling.retire_index++ % RTC_OLD_UFRAGS],
         round->remote.ice_ufrag);
}

static xErrno applyCandidate(RtcPeer *peer, const char *ufrag, const xRtcSdpCandidate *candidate) {
  xRtcIceSignal signal = {.kind = candidate ? xRtcIceSignalKind_Candidate : xRtcIceSignalKind_End};
  strcpy(signal.ufrag, ufrag);
  if (candidate) signal.candidate = candidate->candidate;
  xErrno err = xRtcIceApplyRemoteSignal(peer->ice, peer->now, &signal);
  if (err || !candidate || !sdpHasPortHints(candidate)) return err;
  const xRtcSdpPortHints *ports = &candidate->ports;
  signal.candidate.related      = signal.candidate.address;
  signal.candidate.type         = xRtcIceCandidateType_PredictedPort;
  for (uint8_t i = 0; i < ports->predicted_count; ++i) {
    signal.candidate.address.port = ports->predicted[i];
    err                           = xRtcIceApplyRemoteSignal(peer->ice, peer->now, &signal);
    if (err) return err;
  }
  if (ports->birthday.count) {
    signal.kind     = xRtcIceSignalKind_Birthday;
    signal.birthday = ports->birthday;
    return xRtcIceApplyRemoteSignal(peer->ice, peer->now, &signal);
  }
  return xErrno_Ok;
}

static bool belongs(const PeerRound *round, const PeerTrickle *item) {
  return round && round->has_remote &&
         (!item->negotiation || !round->negotiation || item->negotiation == round->negotiation) &&
         (!item->mid[0] || !strcmp(item->mid, round->remote.mid)) &&
         !strcmp(item->candidate.ufrag, round->remote.ice_ufrag);
}

static xErrno remoteCandidate(RtcPeer *peer, const xRtcSignal *signal) {
  PeerTrickle item = {.negotiation = signal->negotiation,
                      .end = signal->kind == xRtcSignalKind_EndOfCandidates || !signal->size};
  if (item.end && signal->size) return xErrno_InvalidArg;
  if (!item.end) {
    xErrno err = xRtcSdpParseCandidate(signal->data, signal->size, &item.candidate);
    if (err) return err;
  }
  strcpy(item.mid, signal->mid);
  char *ufrag = item.candidate.ufrag;
  if (signal->ufrag[0]) {
    if (*ufrag && strcmp(ufrag, signal->ufrag)) return xErrno_InvalidArg;
    strcpy(ufrag, signal->ufrag);
  }
  PeerRound *known =
    peer->signaling.pending
      ? peer->signaling.pending
      : (peer->signaling.switching ? peer->signaling.switching : peer->signaling.active);
  if (!*ufrag) {
    if (!known || !known->has_remote) return xErrno_InvalidArg;
    strcpy(ufrag, known->remote.ice_ufrag);
  }
  if (retired(peer, ufrag)) return xErrno_NotFound;
  if (known && known->has_remote && !strcmp(ufrag, known->remote.ice_ufrag)) {
    if (!belongs(known, &item)) return xErrno_NotFound;
    if (known->committed) return applyCandidate(peer, ufrag, item.end ? NULL : &item.candidate);
  } else if (peer->signaling.active && !strcmp(ufrag, peer->signaling.active->remote.ice_ufrag)) {
    return xErrno_NotFound;
  } else if (known && signal->negotiation && known->negotiation == signal->negotiation &&
             known->has_remote) {
    return xErrno_NotFound;
  }
  // Keep early signals bounded even when their descriptions never arrive.
  PeerTrickle **link = &peer->signaling.early;
  while (*link) {
    PeerTrickle *p = *link;
    if (item.end == p->end && p->negotiation == item.negotiation && !strcmp(p->mid, item.mid) &&
        !strcmp(p->candidate.ufrag, ufrag) &&
        !memcmp(&p->candidate.candidate.address, &item.candidate.candidate.address,
                sizeof(xRtcAddress))) {
      if (p->candidate.candidate.type == xRtcIceCandidateType_ServerReflexive &&
          sdpHasPortHints(&item.candidate))
        p->candidate.ports = item.candidate.ports;
      return xErrno_Ok;
    }
    link = &(*link)->next;
  }
  if (peer->signaling.early_count >= XRTC_SDP_MAX_CANDIDATES) return xErrno_Busy;
  *link = malloc(sizeof(item));
  if (!*link) return xErrno_NoMemory;
  **link = item;
  ++peer->signaling.early_count;
  return xErrno_Ok;
}

static xErrno installRemote(RtcPeer *peer, const PeerRound *round) {
  const xRtcSdpDescription *remote      = &round->remote;
  xRtcIceSignal             credentials = {.kind = xRtcIceSignalKind_Credentials};
  strcpy(credentials.ufrag, remote->ice_ufrag);
  strcpy(credentials.password, remote->ice_pwd);
  xErrno err = xRtcIceApplyRemoteSignal(peer->ice, peer->now, &credentials);
  if (err) return err;
  for (size_t i = 0; i < remote->candidate_count; ++i) {
    err = applyCandidate(peer, remote->ice_ufrag, &remote->candidates[i]);
    if (err) return err;
  }
  bool          ended = remote->end_of_candidates;
  PeerTrickle **link  = &peer->signaling.early;
  while (*link) {
    PeerTrickle *item = *link;
    if (belongs(round, item)) {
      if (item->end)
        ended = true;
      else
        err = applyCandidate(peer, remote->ice_ufrag, &item->candidate);
    } else if (!retired(peer, item->candidate.ufrag) &&
               (!item->negotiation || item->negotiation != round->negotiation)) {
      link = &item->next;
      continue;
    }
    *link = item->next;
    free(item);
    --peer->signaling.early_count;
    if (err) return err;
  }
  return ended ? applyCandidate(peer, remote->ice_ufrag, NULL) : xErrno_Ok;
}

static bool sameIdentity(const xRtcSdpDescription *a, const xRtcSdpDescription *b) {
  return !strcmp(a->tls_id, b->tls_id) &&
         !memcmp(&a->fingerprint, &b->fingerprint, sizeof(a->fingerprint));
}

xErrno peerSelected(RtcPeer *peer, const xRtcIcePath *path) {
  xRtcPeerState *state = &peer->stats.state;
  PeerRound     *round = peer->signaling.switching;
  if (!round || round->generation != path->generation) {
    // A rollback or a failed restart can re-announce the active path.
    if (peer->signaling.active && peer->signaling.active->generation == path->generation) {
      state->has_path = true;
      state->path     = *path;
      if (peer->association.connected) state->connection = xRtcConnectionState_Connected;
      peerChanged(peer);
      peerWritable(peer);
    }
    return xErrno_Ok;
  }

  xRtcSdpDtlsRole resolved;
  xErrno          err = xRtcSdpResolveRole(round->local.setup, round->remote.setup, &resolved);
  if (err || resolved == xRtcSdpDtlsRole_Unresolved)
    return peerFail(peer, xRtcStage_Signaling, err ? err : xErrno_InvalidState);
  xRtcDtlsRole role =
    resolved == xRtcSdpDtlsRole_Client ? xRtcDtlsRole_Client : xRtcDtlsRole_Server;
  PeerRound *old        = peer->signaling.active;
  bool       reuse_dtls = old && peer->authenticated && peer->role == role &&
                    sameIdentity(&old->remote, &round->remote) &&
                    !strcmp(old->local.tls_id, round->local.tls_id);
  bool reuse_sctp = reuse_dtls && peer->association.connected &&
                    old->remote.sctp_port == round->remote.sctp_port &&
                    old->local.sctp_port == round->local.sctp_port;
  if (old && round->new_ice) retire(peer, old);
  peer->signaling.active    = round;
  peer->signaling.switching = NULL;
  peerFreeRound(old);
  state->has_path   = true;
  state->path       = *path;
  state->connection = reuse_sctp ? xRtcConnectionState_Connected : xRtcConnectionState_Connecting;
  peer->stats.max_send_size = peer->config.max_message_size;
  if (round->remote.max_message_size && round->remote.max_message_size < peer->stats.max_send_size)
    peer->stats.max_send_size = round->remote.max_message_size;
  peerChanged(peer);
  peerWritable(peer);
  return peerStartTransport(peer, role, reuse_dtls, reuse_sctp);
}

static xErrno finishRound(RtcPeer *peer) {
  PeerRound *round = peer->signaling.pending;
  xErrno     err   = installRemote(peer, round);
  if (err) return peerFail(peer, xRtcStage_Ice, err);
  peer->signaling.pending     = NULL;
  peer->signaling.switching   = round;
  peer->stats.state.signaling = xRtcSignalingState_Stable;
  peerChanged(peer);
  if (!round->new_ice) {
    xRtcIcePath path;
    err = xRtcIceGetSelectedPath(peer->ice, &path);
    if (err) return peerFail(peer, xRtcStage_Ice, err);
    err = peerSelected(peer, &path);
    if (err) return err;
  }
  return peerDrive(peer);
}

xErrno xRtcPeerSetLocalDescription(xRtcPeerConnection handle, uint64_t now, const uint8_t *seed,
                                   const xRtcSignal *draft) {
  RtcPeer *peer = handle;
  xErrno   err  = peerEnter(peer, now);
  if (err) return err;
  if (draft && !matches(peer->signaling.pending, draft)) return xErrno_InvalidState;
  err = prepare(peer, seed);
  if (err) return err;
  PeerRound *round = peer->signaling.pending;
  if (peer->event_count > RTC_EVENT_LIMIT - 2) return xErrno_Busy;
  if (round->new_ice) {
    xRtcIceRole role = round->has_remote ? xRtcIceRole_Controlled : xRtcIceRole_Controlling;
    err              = xRtcIceStart(peer->ice, now, role, round->ice_seed);
    if (err) return err;
    xRtcIceStats stats;
    xRtcIceGetStats(peer->ice, &stats);
    round->generation = stats.generation;
  }
  round->committed = true;
  if (round->restart_requested) peer->signaling.restart = false;
  xRtcPeerState *state  = &peer->stats.state;
  state->generation     = round->generation;
  state->gathering_done = round->local.end_of_candidates;
  if (!state->has_path) state->connection = xRtcConnectionState_Connecting;
  // The Gather event can cause synchronous host inputs. Publish the description
  // before exposing it, even if the first candidate will be ready immediately.
  err = publishDescription(peer, round);
  if (err) return peerFail(peer, xRtcStage_Signaling, err);
  if (round->has_remote) return finishRound(peer);
  state->signaling = xRtcSignalingState_HaveLocalOffer;
  peerChanged(peer);
  return peerDrive(peer);
}

static xErrno validateRemote(const RtcPeer *peer, const xRtcSignal *signal,
                             const xRtcSdpDescription *remote) {
  if ((signal->mid[0] && strcmp(signal->mid, remote->mid)) ||
      (signal->ufrag[0] && strcmp(signal->ufrag, remote->ice_ufrag)))
    return xErrno_InvalidArg;
  if (retired(peer, remote->ice_ufrag)) return xErrno_NotFound;
  for (size_t i = 0; i < remote->candidate_count; ++i) {
    const char *ufrag = remote->candidates[i].ufrag;
    if (*ufrag && strcmp(ufrag, remote->ice_ufrag)) return xErrno_NotFound;
  }
  bool answer = signal->kind == xRtcSignalKind_Answer;
  if (answer && strcmp(remote->mid, peer->signaling.pending->local.mid)) return xErrno_InvalidArg;
  if (peer->signaling.active) {
    const xRtcSdpDescription *old = &peer->signaling.active->remote;
    if (strcmp(old->mid, remote->mid)) return xErrno_NotSupported;
    bool restart = strcmp(old->ice_ufrag, remote->ice_ufrag) != 0;
    if (restart != (strcmp(old->ice_pwd, remote->ice_pwd) != 0)) return xErrno_InvalidArg;
    if (answer && restart != peer->signaling.pending->new_ice) return xErrno_NotFound;
    if (!answer && signal->negotiation &&
        signal->negotiation == peer->signaling.active->negotiation)
      return xErrno_NotFound;
  }
  return xErrno_Ok;
}

xErrno xRtcPeerApplyRemoteSignal(xRtcPeerConnection handle, uint64_t now,
                                 const xRtcSignal *signal) {
  RtcPeer *peer = handle;
  if (!signal || (!signal->data && signal->size) || signal->mline_index ||
      !memchr(signal->mid, 0, sizeof(signal->mid)) ||
      !memchr(signal->ufrag, 0, sizeof(signal->ufrag)))
    return xErrno_InvalidArg;
  xErrno err = peerEnter(peer, now);
  if (err) return err;
  if (signal->kind == xRtcSignalKind_Candidate || signal->kind == xRtcSignalKind_EndOfCandidates) {
    err = remoteCandidate(peer, signal);
    return err ? err : peerDrive(peer);
  }
  xRtcPeerState *state  = &peer->stats.state;
  bool           answer = signal->kind == xRtcSignalKind_Answer;
  if (answer) {
    if (state->signaling != xRtcSignalingState_HaveLocalOffer) return xErrno_InvalidState;
    if (signal->negotiation && signal->negotiation != peer->signaling.pending->negotiation)
      return xErrno_NotFound;
  } else if (signal->kind == xRtcSignalKind_Offer) {
    if (state->signaling == xRtcSignalingState_HaveLocalOffer) return xErrno_AlreadyExists;
    if (state->signaling != xRtcSignalingState_Stable || peer->signaling.switching)
      return xErrno_InvalidState;
  } else {
    return xErrno_InvalidArg;
  }

  xRtcSdpDescription remote;
  err = xRtcSdpParse(signal->data, signal->size, answer ? xRtcSdpType_Answer : xRtcSdpType_Offer,
                     &remote);
  if (err) return err;
  err = validateRemote(peer, signal, &remote);
  if (err) {
    xRtcSdpDestroy(&remote);
    return err;
  }
  if (!answer) {
    PeerRound *round = calloc(1, sizeof(*round));
    if (!round) {
      xRtcSdpDestroy(&remote);
      return xErrno_NoMemory;
    }
    // A valid incoming offer invalidates an uncommitted local preview.
    peerFreeRound(peer->signaling.pending);
    peer->signaling.pending = round;
    round->negotiation      = signal->negotiation;
    state->signaling        = xRtcSignalingState_HaveRemoteOffer;
    peerChanged(peer);
  }
  peer->signaling.pending->remote     = remote;
  peer->signaling.pending->has_remote = true;
  return answer ? finishRound(peer) : xErrno_Ok;
}

xErrno xRtcPeerRestartIce(xRtcPeerConnection handle) {
  RtcPeer *peer = handle;
  if (!peer) return xErrno_InvalidArg;
  if (peer->pending_write) return xErrno_Busy;
  if (peer->closing) return xErrno_InvalidState;
  if (peer->signaling.restart) return xErrno_Ok;
  peer->signaling.restart = true;
  if (peer->stats.state.signaling == xRtcSignalingState_Stable) {
    if (peer->signaling.pending) {
      peerFreeRound(peer->signaling.pending);
      peer->signaling.pending = NULL;
    }
    if (peerNeedsNegotiation(peer)) peerChanged(peer);
  }
  return xErrno_Ok;
}

static void discardLocal(RtcPeer *peer, const PeerRound *round) {
  PeerEvent **link = &peer->events;
  peer->last_event = NULL;
  while (*link) {
    PeerEvent     *item  = *link;
    xRtcPeerEvent *event = &item->value;
    bool           signal =
      event->kind == xRtcPeerEventKind_Signal && event->signal.negotiation == round->negotiation;
    bool gather =
      (event->kind == xRtcPeerEventKind_Gather || event->kind == xRtcPeerEventKind_BindBirthday) &&
      round->new_ice;
    if (event->generation == round->generation && (signal || gather)) {
      *link = item->next;
      xRtcPeerEventRelease(event);
      free(item);
      --peer->event_count;
    } else {
      peer->last_event = item;
      link             = &item->next;
    }
  }
  PeerTrickle **at = &peer->signaling.early;
  while (*at) {
    PeerTrickle *item = *at;
    if (item->negotiation && item->negotiation == round->negotiation) {
      *at = item->next;
      --peer->signaling.early_count;
      free(item);
    } else {
      at = &item->next;
    }
  }
  free(peer->hello);
  peer->hello = NULL;
}

static void restore(RtcPeer *peer, PeerRound *round) {
  discardLocal(peer, round);
  if (round->restart_requested) peer->signaling.restart = true;
  peerFreeRound(round);
  xRtcPeerState *state = &peer->stats.state;
  state->signaling     = xRtcSignalingState_Stable;
  xRtcIceStats ice;
  xRtcIceGetStats(peer->ice, &ice);
  state->generation     = ice.generation;
  state->ice            = ice.state;
  state->gathering_done = ice.gathering_done;
  if (!peer->signaling.active) state->connection = xRtcConnectionState_New;
  peerChanged(peer);
}

xErrno xRtcPeerRollback(xRtcPeerConnection handle, uint64_t now) {
  RtcPeer *peer = handle;
  xErrno   err  = peerEnter(peer, now);
  if (err) return err;
  PeerRound *round = peer->signaling.pending;
  if (!round || peer->stats.state.signaling != xRtcSignalingState_HaveLocalOffer)
    return xErrno_InvalidState;
  if (round->new_ice) {
    err = xRtcIceRollback(peer->ice, now, round->generation);
    if (err) return err;
  }
  peer->signaling.pending = NULL;
  restore(peer, round);
  return peerDrive(peer);
}

xErrno peerRestartFailed(RtcPeer *peer, uint64_t generation, xErrno error) {
  PeerRound *round =
    peer->signaling.switching ? peer->signaling.switching : peer->signaling.pending;
  xRtcIcePath path;
  if (!peer->signaling.active || !round || round->generation != generation ||
      xRtcIceGetSelectedPath(peer->ice, &path) != xErrno_Ok ||
      path.generation != peer->signaling.active->generation)
    return peerFail(peer, xRtcStage_Ice, error);
  if (round == peer->signaling.pending)
    peer->signaling.pending = NULL;
  else
    peer->signaling.switching = NULL;
  retire(peer, round);
  restore(peer, round);
  return peerEmit(peer, &(xRtcPeerEvent){.kind         = xRtcPeerEventKind_RestartFailed,
                                         .generation   = generation,
                                         .error        = error,
                                         .failed_stage = xRtcStage_Ice});
}
