/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <stdlib.h>

#include <x/crypto/crc32.h>

#define ICE_REQUESTS        7
#define ICE_PREFERENCE_WAIT (200 * ICE_MS)

static uint32_t reflexivePriority(const IceEndpoint *ep) {
  return (110u << 24) | (ep->host.priority & 0xffffff);
}

void iceMakeCandidate(xRtcIceCandidate *out, const xRtcAddress *address, xRtcIceCandidateType type,
                      uint32_t index) {
  static const uint32_t preferences[] = {126, 100, 110, 0, 99};
  static const char     hex[]         = "0123456789abcdef";
  *out                                = (xRtcIceCandidate){.address = *address, .type = type};
  out->priority                       = (preferences[type] << 24) | ((65535 - index) << 8) | 255;
  uint32_t hash                       = xCrc32(address->ip, address->family == 4 ? 4 : 16);
  out->foundation[0]                  = hex[type];
  for (int i = 0; i < 8; ++i) {
    out->foundation[i + 1] = hex[hash & 15];
    hash >>= 4;
  }
}

static uint64_t pairPriority(const IceGeneration *gen, const IcePair *pair) {
  // An unverified hint must never delay nomination of a usable path.
  if (pair->speculative) return 0;
  uint32_t local          = pair->valid ? pair->mapped.priority : pair->endpoint->host.priority;
  uint32_t remote         = pair->remote.priority;
  uint32_t low            = local < remote ? local : remote;
  uint32_t high           = local > remote ? local : remote;
  bool     control_higher = iceControlling(gen) ? local > remote : remote > local;
  return ((uint64_t)low << 32) + (uint64_t)high * 2 + control_higher;
}

static void stopCheck(IceGeneration *gen, IcePair *pair) {
  if (pair->tx.sends) --gen->stats.in_progress;
  pair->tx = (IceTransaction){0};
}

static void failPair(IceGeneration *gen, IcePair *pair) {
  stopCheck(gen, pair);
  pair->triggered  = false;
  pair->valid      = false;
  pair->nominating = false;
  pair->nominated  = false;
  pair->failed     = true;
}

xErrno icePairRemote(IceGeneration *gen, IceEndpoint *endpoint, const xRtcIceCandidate *candidate,
                     bool triggered, IcePair **out) {
  if (out) *out = NULL;
  if (endpoint->closed || endpoint->host.address.family != candidate->address.family)
    return xErrno_Ok;
  bool     full   = gen->stats.pairs == gen->max_pairs;
  IcePair *victim = NULL;
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (p->endpoint == endpoint && iceSameAddress(&p->remote.address, &candidate->address)) {
      if (triggered) p->speculative = false;
      if (!icePortHint(candidate->type) &&
          (icePortHint(p->remote.type) ||
           (!triggered && p->remote.type == xRtcIceCandidateType_PeerReflexive))) {
        p->remote = *candidate;
        p->failed = false;
      }
      if (out) *out = p;
      return xErrno_Ok;
    }
    if (!full || p->valid || p->triggered || p->nominating || p->nominated) continue;
    if (!victim || (p->failed && !victim->failed) ||
        (p->failed == victim->failed && pairPriority(gen, p) < pairPriority(gen, victim)))
      victim = p;
  }
  IcePair  initial = {.endpoint           = endpoint,
                      .remote             = *candidate,
                      .waiting_permission = endpoint->turn != NULL,
                      .speculative =
                        !triggered && (endpoint->birthday || icePortHint(candidate->type))};
  IcePair *pair;
  if (full) {
    if (!victim ||
        (!triggered && !victim->failed && pairPriority(gen, &initial) <= pairPriority(gen, victim)))
      return xErrno_Ok;
    pair = victim;
    stopCheck(gen, pair);
    initial.next = pair->next;
  } else {
    pair = malloc(sizeof(*pair));
    if (!pair) return xErrno_NoMemory;
    initial.next = gen->pairs;
    gen->pairs   = pair;
    ++gen->stats.pairs;
  }
  *pair = initial;
  if (out) *out = pair;
  return xErrno_Ok;
}

// Both a prediction and a birthday target are tentative remote ports. Only
// an authenticated exchange can promote one to a peer-reflexive candidate.
xErrno icePairPort(IceGeneration *gen, IceEndpoint *endpoint, const xRtcAddress *address,
                   uint32_t index) {
  xRtcIceCandidate hint;
  iceMakeCandidate(&hint, address, xRtcIceCandidateType_PredictedPort, index);
  return icePairRemote(gen, endpoint, &hint, false, NULL);
}

static void changeRole(Ice *ice, IceGeneration *gen) {
  gen->stats.role = iceControlling(gen) ? xRtcIceRole_Controlled : xRtcIceRole_Controlling;
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (p->speculative && p->tx.sends) p->failed = true;
    stopCheck(gen, p);
    p->nominating      = false;
    p->nominated       = false;
    p->cancelled_until = 0;
  }
  gen->next_check = ice->now;
}

static void choosePair(Ice *ice, IceGeneration *gen) {
  if (gen->selected || !iceControlling(gen)) return;
  IcePair *best    = NULL;
  uint64_t pending = 0;
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (p->failed || p->endpoint->closed) continue;
    if (p->nominating) return;
    uint64_t priority = pairPriority(gen, p);
    if (p->valid) {
      if (!best || priority > pairPriority(gen, best)) best = p;
    } else if (priority > pending)
      pending = priority;
  }
  if (!best) {
    gen->prefer_until = ICE_NEVER;
    return;
  }
  // A working peer-reflexive path may outrun a silent, higher-priority
  // advertised address. Bound the wait independently of the check timeout.
  if (gen->prefer_until == ICE_NEVER) {
    gen->prefer_until = iceAfter(ice->now, ICE_PREFERENCE_WAIT);
    if (gen->check_deadline <= gen->prefer_until) gen->prefer_until = ice->now;
  }
  if (pending > pairPriority(gen, best) && ice->now < gen->prefer_until) return;
  best->nominating  = true;
  gen->prefer_until = ICE_NEVER;
}

static void scheduleReply(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const StunMessage *request,
                          const xRtcAddress *source, bool conflict) {
  if (gen->reply_count >= ICE_MAX_CONTROL) return;
  IceReply *reply = calloc(1, sizeof(*reply));
  if (!reply) {
    ice->error = xErrno_NoMemory;
    return;
  }
  reply->endpoint    = ep;
  reply->destination = *source;
  StunWriter w;
  rtcStunBegin(&w, reply->data, sizeof(reply->data),
               conflict ? RTC_BINDING_ERROR : RTC_BINDING_SUCCESS, request->data + 8);
  if (conflict) {
    const uint8_t code[] = {0, 0, 4, 87};
    rtcStunAdd(&w, RTC_ERROR_CODE, code, sizeof(code));
  } else {
    rtcStunAddAddress(&w, RTC_XOR_MAPPED, source);
  }
  xErrno err = rtcStunFinish(&w, (const uint8_t *)gen->local.password, strlen(gen->local.password));
  if (err) {
    ice->error = err;
    free(reply);
    return;
  }
  reply->size = w.size;
  if (gen->reply_tail)
    gen->reply_tail->next = reply;
  else
    gen->replies = reply;
  gen->reply_tail = reply;
  ++gen->reply_count;
}

static bool validUsername(IceGeneration *gen, StunAttr name) {
  size_t local = strlen(gen->local.ufrag);
  if (name.size < local + 5 || name.size > local + 1 + XRTC_ICE_CREDENTIAL_MAX ||
      memcmp(name.data, gen->local.ufrag, local) || name.data[local] != ':')
    return false;
  size_t         length = name.size - local - 1;
  const uint8_t *remote = name.data + local + 1;
  if (memchr(remote, 0, length) || memchr(remote, ':', length)) return false;
  if (gen->remote.ufrag[0])
    return strlen(gen->remote.ufrag) == length && !memcmp(remote, gen->remote.ufrag, length);
  if (gen->early_ufrag[0])
    return strlen(gen->early_ufrag) == length && !memcmp(remote, gen->early_ufrag, length);
  memcpy(gen->early_ufrag, remote, length);
  return true;
}

static xErrno request(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcAddress *source,
                      const StunMessage *msg) {
  if (!msg->fingerprint ||
      !rtcStunVerify(msg, (const uint8_t *)gen->local.password, strlen(gen->local.password)) ||
      !validUsername(gen, rtcStunFind(msg, RTC_USERNAME)))
    return xErrno_Ok;
  StunAttr controlling = rtcStunFind(msg, RTC_ICE_CONTROLLING);
  StunAttr controlled  = rtcStunFind(msg, RTC_ICE_CONTROLLED);
  StunAttr priority    = rtcStunFind(msg, RTC_PRIORITY);
  StunAttr use         = rtcStunFind(msg, RTC_USE_CANDIDATE);
  if (!priority.data && !controlling.data && !controlled.data && !use.data) {
    // Consent freshness requests have neither PRIORITY nor a role.
    scheduleReply(ice, gen, ep, msg, source, false);
    return ice->error;
  }
  if (priority.size != 4 || use.size || (use.data && !controlling.data) ||
      (controlling.data && controlled.data))
    return xErrno_Ok;
  StunAttr role = controlling.data ? controlling : controlled;
  if (role.size != 8 || !stunGet32(priority.data) || stunGet32(priority.data) > INT32_MAX)
    return xErrno_Ok;
  if (!gen->selected && iceControlling(gen) == (controlling.data != NULL)) {
    uint64_t peer_tie = ((uint64_t)stunGet32(role.data) << 32) | stunGet32(role.data + 4);
    if ((gen->tie_breaker >= peer_tie) == iceControlling(gen)) {
      scheduleReply(ice, gen, ep, msg, source, true);
      return ice->error;
    }
    changeRole(ice, gen);
  }
  scheduleReply(ice, gen, ep, msg, source, false);
  if (gen->selected || ice->error) return ice->error;
  xRtcIceCandidate candidate;
  iceMakeCandidate(&candidate, source, xRtcIceCandidateType_PeerReflexive, gen->stats.pairs);
  candidate.priority = stunGet32(priority.data);
  IcePair *pair      = NULL;
  xErrno   err       = icePairRemote(gen, ep, &candidate, true, &pair);
  if (err || !pair) return err;
  if (use.data && !iceControlling(gen)) pair->nominated = true;
  if (pair->valid && iceAfter(pair->last_response, ICE_CONSENT_LIFETIME) <= ice->now)
    pair->valid = false;
  if (pair->valid) {
    if (pair->nominated) iceSelect(ice, gen, pair);
  } else if (!pair->triggered) {
    if (pair->tx.sends && pair->cancelled_until <= ice->now) {
      // A crossed check remains eligible for its original response, even
      // though we replace its retry schedule with a triggered check.
      memcpy(pair->cancelled_id, pair->tx.id, RTC_STUN_ID);
      pair->cancelled_until = iceAfter(ice->now, ICE_CONSENT_LIFETIME);
      stopCheck(gen, pair);
    }
    if (!pair->tx.sends) pair->triggered = true;
    pair->failed = false;
  }
  return ice->error;
}

static bool responseMatches(const IceTransaction *tx, const StunMessage *msg) {
  return tx->sends && !memcmp(tx->id, msg->data + 8, RTC_STUN_ID);
}

static xRtcIceCandidate localMapping(IceGeneration *gen, IceEndpoint *ep, xRtcAddress mapped) {
  if (iceSameAddress(&mapped, &ep->host.address)) return ep->host;
  xRtcIceCandidate candidate;
  iceMakeCandidate(&candidate, &mapped, xRtcIceCandidateType_PeerReflexive, 0);
  candidate.priority = reflexivePriority(ep);
  candidate.related  = ep->host.address;
  for (IceBinding *b = gen->bindings; b; b = b->next) {
    if (b->endpoint == ep && iceSameAddress(&mapped, &b->candidate.address)) return b->candidate;
  }
  return candidate;
}

// A response is matched by endpoint, source, transaction and integrity before
// reaching this point. A role conflict also proves the peer is at this address.
static void confirmRemote(IceGeneration *gen, IcePair *pair) {
  pair->speculative = false;
  if (!icePortHint(pair->remote.type)) return;
  xRtcAddress source = pair->remote.address;
  iceMakeCandidate(&pair->remote, &source, xRtcIceCandidateType_PeerReflexive, gen->stats.pairs);
}

static void stopPortChecks(IceGeneration *gen) {
  free(gen->hints);
  gen->hints = NULL;
  if (gen->birthday) {
    gen->birthday->due          = ICE_NEVER;
    gen->birthday->bind_pending = false;
    gen->birthday->unbound      = 0;
  }
  for (IcePair *p = gen->pairs; p; p = p->next)
    if (p->speculative) failPair(gen, p);
}

static xErrno checkResponse(Ice *ice, IceGeneration *gen, IcePair *pair, const StunMessage *msg,
                            bool cancelled) {
  if (msg->type == RTC_BINDING_ERROR) {
    if (cancelled) return xErrno_Ok;
    if (rtcStunError(msg) == 487 && pair->sent_controlling == iceControlling(gen)) {
      confirmRemote(gen, pair);
      changeRole(ice, gen);
      pair->triggered = true;
      return iceRandom(gen, (uint8_t *)&gen->tie_breaker, sizeof(gen->tie_breaker));
    }
    failPair(gen, pair);
    return xErrno_Ok;
  }
  xRtcAddress mapped;
  if (!rtcStunAddress(msg, RTC_XOR_MAPPED, &mapped) || !iceValidAddress(&mapped) ||
      mapped.family != pair->endpoint->host.address.family)
    return xErrno_Ok;
  bool selected = iceControlling(gen) ? pair->nominating && !cancelled : pair->nominated;
  stopCheck(gen, pair);
  pair->cancelled_until = 0;
  pair->triggered       = false;
  pair->valid           = true;
  pair->failed          = false;
  pair->last_response   = ice->now;
  confirmRemote(gen, pair);
  if (icePortsEnabled(ice) && gen->stats.state == xRtcIceState_Checking) stopPortChecks(gen);
  pair->mapped = localMapping(gen, pair->endpoint, mapped);
  iceState(ice, gen, xRtcIceState_Connected, xErrno_Ok);
  if (selected)
    iceSelect(ice, gen, pair);
  else
    choosePair(ice, gen);
  return ice->error;
}

xErrno iceReceiveStun(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcAddress *source,
                      const StunMessage *msg) {
  if (msg->type == RTC_BINDING) return request(ice, gen, ep, source, msg);
  if (msg->type != RTC_BINDING_SUCCESS && msg->type != RTC_BINDING_ERROR) return xErrno_Ok;
  if (!gen->stats.gathering_done) {
    for (IceBinding *b = gen->bindings; b; b = b->next) {
      if (b->endpoint != ep || b->done || !iceSameAddress(&b->server, source) ||
          !responseMatches(&b->tx, msg))
        continue;
      if (msg->type == RTC_BINDING_SUCCESS) {
        xRtcAddress mapped;
        if (!rtcStunAddress(msg, RTC_XOR_MAPPED, &mapped) || !iceValidAddress(&mapped) ||
            mapped.family != source->family)
          return xErrno_Ok;
        iceMap(ice, gen, b, &mapped);
      }
      b->done = true;
      iceGatherProgress(ice, gen);
      return ice->error;
    }
  }
  if (!msg->fingerprint || !gen->remote.ufrag[0] ||
      !rtcStunVerify(msg, (const uint8_t *)gen->remote.password, strlen(gen->remote.password)))
    return xErrno_Ok;
  if (gen->selected) {
    if (gen->selected != ep || !iceSameAddress(source, &gen->path.remote.address)) return xErrno_Ok;
    for (size_t i = 0; i < ICE_MAX_CONSENTS; ++i) {
      IceConsent *consent = &gen->consents[i];
      if (!consent->pending || memcmp(consent->id, msg->data + 8, RTC_STUN_ID)) continue;
      consent->pending = false;
      if (msg->type == RTC_BINDING_SUCCESS) {
        ++gen->stats.consent_responses;
        gen->consent_expiry = iceAfter(ice->now, ICE_CONSENT_LIFETIME);
      } else if (rtcStunError(msg) == 403) {
        ice->last_consent_lost = gen->stats.generation;
        iceFail(ice, gen, xErrno_Cancelled);
      }
      break;
    }
    return ice->error;
  }
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (p->endpoint != ep || !iceSameAddress(source, &p->remote.address)) continue;
    bool cancelled =
      p->cancelled_until > ice->now && !memcmp(p->cancelled_id, msg->data + 8, RTC_STUN_ID);
    if (cancelled || responseMatches(&p->tx, msg))
      return checkResponse(ice, gen, p, msg, cancelled);
  }
  return xErrno_Ok;
}

void iceScheduleConsent(Ice *ice, IceGeneration *gen) {
  uint32_t jitter;
  xErrno   err = iceRandom(gen, (uint8_t *)&jitter, sizeof(jitter));
  if (err) {
    ice->error = err;
    return;
  }
  gen->next_consent = iceAfter(ice->now, (4000 + jitter % 2001) * ICE_MS);
  gen->consent_tx   = (IceTransaction){0};
}

static bool expired(IceTransaction *tx, uint64_t now) {
  return tx->sends >= ICE_REQUESTS && now >= tx->due;
}

static bool pendingCheck(const IcePair *p) {
  return !p->failed && !p->endpoint->closed && !p->waiting_permission &&
         (!p->valid || p->nominating);
}

// Only one grant can be outstanding. Partial batches can still be used
// while the host supplies the rest, without a timer polling the host.
static uint64_t birthdayDeadline(const IceGeneration *gen) {
  const IceBirthday *plan = gen->birthday;
  if (!plan || !plan->target || plan->issued == plan->limit || plan->bind_pending ||
      plan->unbound || plan->base->closed || plan->base->blocked ||
      gen->stats.state != xRtcIceState_Checking)
    return ICE_NEVER;
  return plan->due > gen->next_check ? plan->due : gen->next_check;
}

// Unsent checks take precedence, including a blocked socket from this
// batch. Sent checks stay matchable without waiting for their retries.
static bool beforeBirthday(const IcePair *pair) {
  return !pair->tx.sends && (!pair->endpoint->blocked || pair->endpoint->birthday);
}

void iceCheckTimers(Ice *ice, IceGeneration *gen) {
  if (gen->stats.state == xRtcIceState_Failed) return;
  if (gen->selected && ice->now >= gen->retire_at) icePruneUnselected(ice, gen);
  if (gen->relay_count) {
    xErrno err = iceRelayTick(ice, gen);
    if (err) {
      iceFail(ice, gen, err);
      return;
    }
  }
  if (gen->selected) {
    if (ice->now >= gen->consent_expiry) {
      ice->last_consent_lost = gen->stats.generation;
      iceFail(ice, gen, xErrno_Timeout);
    }
    return;
  }
  if (ice->now >= gen->check_deadline) {
    iceFail(ice, gen, xErrno_Timeout);
    return;
  }
  if (ice->now >= gen->gather_deadline) {
    iceFinishGathering(ice, gen);
    if (ice->config.policy == xRtcIcePolicy_RelayOnly && !gen->stats.local_candidates) {
      iceFail(ice, gen, xErrno_Timeout);
      return;
    }
  }
  if (!gen->stats.gathering_done) {
    for (IceBinding *b = gen->bindings; b; b = b->next)
      if (b->endpoint->closed || expired(&b->tx, ice->now)) b->done = true;
    iceGatherProgress(ice, gen);
  }
  bool advance = ice->now >= birthdayDeadline(gen);
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (!p->failed && (p->endpoint->closed || expired(&p->tx, ice->now))) failPair(gen, p);
    if (advance && beforeBirthday(p) && pendingCheck(p)) advance = false;
  }
  if (advance) iceAdvanceBirthday(ice, gen);
  choosePair(ice, gen);
}

uint64_t iceNextDeadline(const IceGeneration *gen) {
  if (!gen || gen->stats.state == xRtcIceState_Failed) return ICE_NEVER;
  uint64_t next = gen->check_deadline;
  if (gen->relay_count) {
    for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
      uint64_t due;
      if (ep->turn && xRtcTurnPollTimeout(ep->turn, &due) == xErrno_Ok) iceEarlier(&next, due);
    }
  }
  if (gen->selected) {
    iceEarlier(&next, gen->retire_at);
    iceEarlier(&next, gen->consent_expiry);
    if (!gen->selected->blocked) iceEarlier(&next, gen->next_consent);
    return next;
  }
  iceEarlier(&next, gen->gather_deadline);
  iceEarlier(&next, gen->prefer_until);
  for (IceBinding *b = gen->bindings; b; b = b->next)
    if (!b->done && (!b->endpoint->blocked || b->tx.sends == ICE_REQUESTS))
      iceEarlier(&next, b->tx.due);
  if (gen->remote.ufrag[0]) {
    uint64_t birthday = birthdayDeadline(gen);
    for (IcePair *p = gen->pairs; p; p = p->next) {
      if (!pendingCheck(p)) continue;
      if (birthday != ICE_NEVER && beforeBirthday(p)) birthday = ICE_NEVER;
      if (p->tx.sends == ICE_REQUESTS)
        iceEarlier(&next, p->tx.due);
      else if (!p->endpoint->blocked)
        iceEarlier(&next, p->tx.due > gen->next_check ? p->tx.due : gen->next_check);
    }
    iceEarlier(&next, birthday);
  }
  return next;
}

static bool preferCheck(const IceGeneration *gen, const IcePair *pair, const IcePair *best) {
  if (pair->triggered != best->triggered) return pair->triggered;
  if (pair->speculative != best->speculative) return !pair->speculative;
  if (pair->speculative) {
    // Birthday sockets share one target. Use binding order to break the tie
    // so later sockets cannot keep overtaking earlier ones during a batch.
    if (pair->endpoint->birthday && best->endpoint->birthday)
      return pair->endpoint->host.priority > best->endpoint->host.priority;
    return pair->remote.priority > best->remote.priority;
  }
  // An unanswered high-priority address must not keep consuming every
  // pacing slot while lower-priority paths still await their first check.
  if (pair->tx.sends != best->tx.sends) return pair->tx.sends < best->tx.sends;
  return pairPriority(gen, pair) > pairPriority(gen, best);
}

static IcePair *nextPair(IceGeneration *gen, uint64_t now) {
  if (!gen->remote.ufrag[0] || now < gen->next_check) return NULL;
  IcePair *best = NULL;
  for (IcePair *p = gen->pairs; p; p = p->next) {
    if (!pendingCheck(p) || p->endpoint->blocked || p->tx.due > now) continue;
    if (p->nominating) return p;
    if (!best || preferCheck(gen, p, best)) best = p;
  }
  return best;
}

static xErrno prepareRequest(Ice *ice, IceGeneration *gen, IceEndpoint *ep, IceTransaction *tx,
                             IceWriteKind kind, IcePair *pair, xRtcIceWrite *out) {
  if (!tx->prepared) {
    xErrno err = iceRandom(gen, tx->id, RTC_STUN_ID);
    if (err) return err;
    tx->prepared = true;
  }
  StunWriter w;
  rtcStunBegin(&w, ice->pending.buffer, sizeof(ice->pending.buffer), RTC_BINDING, tx->id);
  const char *password = NULL;
  if (kind != IceWriteBinding) {
    char   username[2 * XRTC_ICE_CREDENTIAL_MAX + 2];
    size_t remote = strlen(gen->remote.ufrag);
    size_t local  = strlen(gen->local.ufrag);
    memcpy(username, gen->remote.ufrag, remote);
    username[remote] = ':';
    memcpy(username + remote + 1, gen->local.ufrag, local);
    rtcStunAdd(&w, RTC_USERNAME, username, remote + 1 + local);
    password = gen->remote.password;
    if (kind == IceWriteCheck) {
      uint8_t value[8];
      stunPut32(value, reflexivePriority(ep));
      rtcStunAdd(&w, RTC_PRIORITY, value, 4);
      stunPut32(value, (uint32_t)(gen->tie_breaker >> 32));
      stunPut32(value + 4, (uint32_t)gen->tie_breaker);
      pair->sent_controlling = iceControlling(gen);
      rtcStunAdd(&w, pair->sent_controlling ? RTC_ICE_CONTROLLING : RTC_ICE_CONTROLLED, value, 8);
      if (pair->nominating) rtcStunAdd(&w, RTC_USE_CANDIDATE, NULL, 0);
    }
  }
  xErrno err = rtcStunFinish(&w, (const uint8_t *)password, password ? strlen(password) : 0);
  if (err) return err;
  ice->pending.kind       = kind;
  ice->pending.generation = gen;
  ice->pending.endpoint   = ep;
  ice->pending.pair       = pair;
  out->data               = w.data;
  out->size               = w.size;
  return xErrno_Ok;
}

xErrno icePollControl(Ice *ice, IceGeneration *gen, xRtcIceWrite *out) {
  if (!gen || gen->stats.state == xRtcIceState_Failed) return xErrno_Again;
  for (IceReply *reply = gen->replies; reply; reply = reply->next) {
    if (reply->endpoint->blocked || reply->endpoint->closed) continue;
    ice->pending = (IcePending){
      .kind = IceWriteReply, .endpoint = reply->endpoint, .generation = gen, .reply = reply};
    out->destination = reply->destination;
    out->data        = reply->data;
    out->size        = reply->size;
    return xErrno_Ok;
  }
  if (gen->selected) {
    if (ice->now < gen->next_consent || gen->selected->blocked) return xErrno_Again;
    out->destination = gen->path.remote.address;
    return prepareRequest(ice, gen, gen->selected, &gen->consent_tx, IceWriteConsent, NULL, out);
  }
  IcePair *pair = nextPair(gen, ice->now);
  if (pair) {
    out->destination = pair->remote.address;
    return prepareRequest(ice, gen, pair->endpoint, &pair->tx, IceWriteCheck, pair, out);
  }
  for (IceBinding *b = gen->bindings; b; b = b->next) {
    if (b->done || b->endpoint->blocked || b->tx.due > ice->now) continue;
    ice->pending.binding = b;
    out->destination     = b->server;
    return prepareRequest(ice, gen, b->endpoint, &b->tx, IceWriteBinding, NULL, out);
  }
  return xErrno_Again;
}

static void sent(Ice *ice, IceTransaction *tx) {
  ++tx->sends;
  uint64_t delay = tx->sends == ICE_REQUESTS ? 8000 * ICE_MS : ICE_INITIAL_RTO << (tx->sends - 1);
  tx->due        = iceAfter(ice->now, delay);
}

void iceControlResult(Ice *ice, IcePending *pending, xErrno status) {
  IceGeneration *gen = pending->generation;
  switch (pending->kind) {
  case IceWriteReply: {
    IceReply *prev = NULL;
    IceReply *it   = gen->replies;
    while (it != pending->reply) {
      prev = it;
      it   = it->next;
    }
    if (prev)
      prev->next = it->next;
    else
      gen->replies = it->next;
    if (gen->reply_tail == it) gen->reply_tail = prev;
    --gen->reply_count;
    free(it);
    break;
  }
  case IceWriteCheck: {
    IcePair *pair = pending->pair;
    if (status != xErrno_Ok) {
      failPair(gen, pair);
      break;
    }
    if (!pair->tx.sends)
      ++gen->stats.in_progress;
    else
      ++gen->stats.retransmissions;
    ++gen->stats.checks_sent;
    sent(ice, &pair->tx);
    // A hint gets one submission. Keep the transaction matchable for late
    // responses without retrying it or extending the session deadline.
    if (pair->speculative) pair->tx.due = gen->check_deadline;
    pair->triggered = false;
    gen->next_check = iceAfter(ice->now, ICE_PACING);
    break;
  }
  case IceWriteBinding:
    if (status == xErrno_Ok) {
      if (icePortsEnabled(ice) && !pending->binding->tx.sends)
        pending->binding->send_order = ++pending->endpoint->binding_count;
      sent(ice, &pending->binding->tx);
    } else {
      pending->binding->done = true;
      iceGatherProgress(ice, gen);
    }
    break;
  case IceWriteConsent: {
    if (status == xErrno_Ok) {
      ++gen->stats.consent_requests;
      IceConsent *consent = &gen->consents[gen->consent_index++ % ICE_MAX_CONSENTS];
      memcpy(consent->id, gen->consent_tx.id, RTC_STUN_ID);
      consent->pending = true;
    }
    iceScheduleConsent(ice, gen);
    break;
  }
  default:
    break;
  }
}
