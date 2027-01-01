/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/crypto/hmac_sha256.h>

#define ICE_RETIRED_PORT_HINT 5

// Derive independent transaction IDs and credentials without depending on
// the host clock or an OS random source. A generation owns its counter.
xErrno iceRandom(IceGeneration *gen, uint8_t *data, size_t size) {
  uint8_t counter[8], digest[32];
  if (size > sizeof(digest) || gen->counter == UINT64_MAX) return xErrno_InvalidState;
  ++gen->counter;
  stunPut32(counter, (uint32_t)(gen->counter >> 32));
  stunPut32(counter + 4, (uint32_t)gen->counter);
  xErrno err = xHmacSha256(gen->seed, sizeof(gen->seed), counter, sizeof(counter), digest);
  if (!err) memcpy(data, digest, size);
  return err;
}

static xErrno credentials(IceGeneration *gen) {
  static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/";
  uint8_t           bytes[32];
  xErrno            err = iceRandom(gen, bytes, sizeof(bytes));
  if (err) return err;
  for (size_t i = 0; i < 8; ++i)
    gen->local.ufrag[i] = alphabet[bytes[i] & 63];
  for (size_t i = 0; i < 24; ++i)
    gen->local.password[i] = alphabet[bytes[i + 8] & 63];
  return iceRandom(gen, (uint8_t *)&gen->tie_breaker, sizeof(gen->tie_breaker));
}

xErrno xRtcIcePrepareCredentials(const uint8_t *seed, xRtcIceSignal *out) {
  if (!seed || !out) return xErrno_InvalidArg;
  IceGeneration preview = {0};
  memcpy(preview.seed, seed, sizeof(preview.seed));
  xErrno err = credentials(&preview);
  if (err) return err;
  *out      = preview.local;
  out->kind = xRtcIceSignalKind_Credentials;
  return xErrno_Ok;
}

static void appendEvent(Ice *ice, IceEventNode *node) {
  node->next = NULL;
  if (ice->last)
    ice->last->next = node;
  else
    ice->first = node;
  ice->last = node;
}

void iceEmit(Ice *ice, const xRtcIceEvent *event) {
  if (ice->error) return;
  if (ice->event_count >= ICE_MAX_EVENTS) {
    ice->error = xErrno_Busy;
    return;
  }
  IceEventNode *node = malloc(sizeof(*node) + sizeof(*event));
  if (!node) {
    ice->error = xErrno_NoMemory;
    return;
  }
  node->generation        = event->generation;
  node->released_endpoint = 0;
  *node->value            = *event;
  ++ice->event_count;
  appendEvent(ice, node);
}

void iceState(Ice *ice, IceGeneration *gen, xRtcIceState state, xErrno error) {
  if (gen->stats.state == state) return;
  gen->stats.state = state;
  iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_State,
                               .generation = gen->stats.generation,
                               .state      = state,
                               .error      = error});
}

IceEndpoint *iceEndpoint(IceGeneration *gen, uint32_t id) {
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next)
    if (ep->id == id && !ep->closed) return ep;
  return NULL;
}

void iceReleaseEndpoint(Ice *ice, IceEndpoint *ep) {
  // Reserve the release node before accepting the endpoint, so shutdown
  // can always hand its id back, including after allocation failure.
  if (ep->release) {
    // Both generations can return their entire socket sets at once. These
    // preallocated nodes must leave room for state and selection events.
    ++ice->release_count;
    appendEvent(ice, ep->release);
    ep->release = NULL;
  }
  ep->closed = true;
  xRtcTurnDestroy(ep->turn);
  ep->turn = NULL;
}

// Only unpublished relays can retire while a checklist is still live. Keep
// their dedicated transport until the final Refresh has been submitted.
static void retireEndpoints(Ice *ice, IceGeneration *gen, bool unpublished_only) {
  IceEndpoint **slot = &gen->endpoints;
  while (*slot) {
    IceEndpoint *ep = *slot;
    if (ep->closed || ep == gen->selected ||
        (unpublished_only && (!ep->turn || ep->host.address.family))) {
      slot = &ep->next;
      continue;
    }
    if (xRtcTurnNeedsRelease(ep->turn, ice->now) && !xRtcTurnClose(ep->turn, ice->now)) {
      *slot        = ep->next;
      ep->closed   = true;
      ep->blocked  = false;
      ep->next     = ice->retired;
      ice->retired = ep;
    } else {
      iceReleaseEndpoint(ice, ep);
      slot = &ep->next;
    }
  }
}

void icePruneUnselected(Ice *ice, IceGeneration *gen) {
  // A completed checklist no longer needs candidate pairs. Drop all references
  // to retiring endpoints before the final TURN write can free their storage.
  gen->retire_at = ICE_NEVER;
  free(gen->hints);
  gen->hints = NULL;
  while (gen->pairs) {
    IcePair *pair = gen->pairs;
    gen->pairs    = pair->next;
    free(pair);
  }
  while (gen->bindings) {
    IceBinding *binding = gen->bindings;
    gen->bindings       = binding->next;
    free(binding);
  }
  IceReply **slot = &gen->replies;
  gen->reply_tail = NULL;
  while (*slot) {
    IceReply *reply = *slot;
    if (reply->endpoint == gen->selected) {
      gen->reply_tail = reply;
      slot            = &reply->next;
    } else {
      *slot = reply->next;
      --gen->reply_count;
      free(reply);
    }
  }
  retireEndpoints(ice, gen, false);
  free(gen->birthday);
  gen->birthday = NULL;
  // No checklist or reply references the spare endpoints any more. Keep
  // data and consent lookups independent of the size of the original set.
  while (gen->endpoints) {
    IceEndpoint *ep = gen->endpoints;
    gen->endpoints  = ep->next;
    if (ep != gen->selected) free(ep);
  }
  gen->endpoints = gen->selected;
  if (gen->selected) gen->selected->next = NULL;
  gen->relay_count = gen->selected && gen->selected->turn ? 1 : 0;
}

void iceFreeGeneration(Ice *ice, IceGeneration *gen) {
  if (!gen) return;
  gen->selected = NULL;
  icePruneUnselected(ice, gen);
  free(gen->candidates);
  free(gen);
}

void iceEmitSignal(Ice *ice, IceGeneration *gen, const xRtcIceCandidate *candidate) {
  xRtcIceEvent event = {.kind = xRtcIceEventKind_Signal, .generation = gen->stats.generation};
  memcpy(event.signal.ufrag, gen->local.ufrag, sizeof(event.signal.ufrag));
  if (candidate) {
    event.signal.kind      = xRtcIceSignalKind_Candidate;
    event.signal.candidate = *candidate;
    if (!icePortHint(candidate->type)) ++gen->stats.local_candidates;
  } else {
    event.signal.kind = xRtcIceSignalKind_End;
  }
  iceEmit(ice, &event);
}

static void endGathering(Ice *ice, IceGeneration *gen) {
  if (gen->stats.gathering_done) return;
  gen->stats.gathering_done = true;
  gen->gather_deadline      = ICE_NEVER;
  for (IceBinding *b = gen->bindings; b; b = b->next)
    b->done = true;
  retireEndpoints(ice, gen, true);
  iceEmitSignal(ice, gen, NULL);
}

void iceFinishGathering(Ice *ice, IceGeneration *gen) {
  if (gen->stats.gathering_done) return;
  if (icePortsEnabled(ice) && gen->stats.state == xRtcIceState_Checking)
    icePublishPortHints(ice, gen);
  endGathering(ice, gen);
  if (gen->stats.remote_done) icePairPortHints(ice, gen);
}

void iceGatherProgress(Ice *ice, IceGeneration *gen) {
  if (!gen->inputs_done || gen->stats.gathering_done) return;
  for (IceBinding *b = gen->bindings; b; b = b->next)
    if (!b->done) return;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next)
    if (ep->turn && !ep->host.address.family) return;
  iceFinishGathering(ice, gen);
}

void iceFail(Ice *ice, IceGeneration *gen, xErrno error) {
  if (gen->stats.state == xRtcIceState_Failed) return;
  if (ice->previous && gen == ice->previous) {
    // Packets already accepted on this path cannot be sent using a future grant.
    iceClearQueue(&ice->outgoing);
    ice->previous = NULL;
    iceFreeGeneration(ice, gen);
    return;
  }
  endGathering(ice, gen);
  gen->selected          = NULL;
  gen->stats.in_progress = 0;
  iceState(ice, gen, xRtcIceState_Failed, error);
  if (ice->previous) {
    ice->current  = ice->previous;
    ice->previous = NULL;
    iceFreeGeneration(ice, gen);
    iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_Selected,
                                 .generation = ice->current->stats.generation,
                                 .path       = ice->current->path});
    return;
  }
  iceClearQueue(&ice->outgoing);
  icePruneUnselected(ice, gen);
}

void iceSelect(Ice *ice, IceGeneration *gen, IcePair *pair) {
  if (gen->selected) return;
  gen->selected = pair->endpoint;
  gen->path     = (xRtcIcePath){.generation        = gen->stats.generation,
                                .endpoint          = pair->endpoint->id,
                                .local             = pair->mapped,
                                .remote            = pair->remote,
                                .max_datagram_size = ice->config.max_datagram_size};
  if (gen->selected->turn) {
    size_t limit = xRtcTurnMaxPayload(gen->selected->turn, &pair->remote.address);
    if (gen->path.max_datagram_size > limit) gen->path.max_datagram_size = limit;
  }
  gen->consent_expiry = iceAfter(pair->last_response, ICE_CONSENT_LIFETIME);
  iceScheduleConsent(ice, gen);
  gen->check_deadline    = ICE_NEVER;
  gen->stats.in_progress = 0;
  endGathering(ice, gen);
  // RFC 8445 section 8.3.1 keeps spare candidates available for late checks.
  // The stable side can also have hundreds of pairs on its only endpoint.
  bool spares    = gen->endpoint_count > 1 || (gen->birthday && gen->birthday->target);
  gen->retire_at = spares ? iceAfter(ice->now, ICE_CANDIDATE_GRACE) : ICE_NEVER;
  if (ice->previous) iceClearQueue(&ice->outgoing);
  iceFreeGeneration(ice, ice->previous);
  ice->previous = NULL;
  if (gen->selected->turn)
    xRtcTurnHandleChannelBind(gen->selected->turn, ice->now, &gen->path.remote.address);
  iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_Selected,
                               .generation = gen->stats.generation,
                               .path       = gen->path});
  iceState(ice, gen, xRtcIceState_Completed, xErrno_Ok);
  iceWritable(ice);
}

xErrno xRtcIceCreate(const xRtcIceConfig *config, xRtcIceTransport *out) {
  if (!out) return xErrno_InvalidArg;
  *out                   = NULL;
  xRtcIceConfig settings = {0};
  if (config) settings = *config;
  if (!settings.check_timeout_ms) settings.check_timeout_ms = 39500;
  if (!settings.gather_timeout_ms) settings.gather_timeout_ms = 5000;
  if (!settings.queue_capacity) settings.queue_capacity = 64;
  if (!settings.max_datagram_size) settings.max_datagram_size = 1200;
  if (!settings.max_receive_size) settings.max_receive_size = settings.max_datagram_size;
  if (settings.policy < xRtcIcePolicy_All || settings.policy > xRtcIcePolicy_RelayOnly ||
      settings.max_datagram_size > 65507 || settings.max_receive_size > 65535 ||
      settings.max_pairs > ICE_MAX_CANDIDATES * ICE_MAX_GATHER_ENDPOINTS)
    return xErrno_InvalidArg;
  Ice *ice = calloc(1, sizeof(*ice));
  if (!ice) return xErrno_NoMemory;
  ice->config = settings;
  *out        = ice;
  return xErrno_Ok;
}

xErrno xRtcIceStart(xRtcIceTransport handle, uint64_t now, xRtcIceRole role, const uint8_t *seed) {
  Ice *ice = handle;
  if (!ice || !seed || (role != xRtcIceRole_Controlling && role != xRtcIceRole_Controlled) ||
      now < ice->now || now == ICE_NEVER)
    return xErrno_InvalidArg;
  if (ice->closed || ice->previous ||
      (ice->current && !ice->current->selected && ice->current->stats.state != xRtcIceState_Failed))
    return xErrno_InvalidState;
  if (ice->error) return ice->error;
  if (ice->pending.kind || ice->event_count + ice->release_count > ICE_MAX_EVENTS - 3)
    return xErrno_Busy;
  if (ice->current && !memcmp(ice->current->seed, seed, XRTC_ICE_SEED_SIZE))
    return xErrno_InvalidArg;
  IceGeneration *gen = calloc(1, sizeof(*gen));
  if (!gen) return xErrno_NoMemory;
  memcpy(gen->seed, seed, sizeof(gen->seed));
  xErrno err = credentials(gen);
  if (err) {
    free(gen);
    return err;
  }
  if (ice->birthday_limit) {
    gen->birthday = calloc(1, sizeof(*gen->birthday));
    if (!gen->birthday) {
      free(gen);
      return xErrno_NoMemory;
    }
    gen->birthday->due = ICE_NEVER;
  }
  gen->stats.generation = ++ice->generation_id;
  gen->stats.role       = role;
  gen->max_pairs        = ice->config.max_pairs ? ice->config.max_pairs : ICE_DEFAULT_PAIRS;
  gen->local.kind       = xRtcIceSignalKind_Credentials;
  gen->gather_deadline  = iceAfter(now, ice->config.gather_timeout_ms * ICE_MS);
  gen->check_deadline   = ICE_NEVER;
  gen->prefer_until     = ICE_NEVER;
  gen->next_check       = now;
  ice->now              = now;
  if (ice->current && ice->current->selected)
    ice->previous = ice->current;
  else
    iceFreeGeneration(ice, ice->current);
  ice->current = gen;
  iceEmit(ice,
          &(xRtcIceEvent){.kind = xRtcIceEventKind_Gather, .generation = gen->stats.generation});
  iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_Signal,
                               .generation = gen->stats.generation,
                               .signal     = gen->local});
  iceState(ice, gen, xRtcIceState_Checking, xErrno_Ok);
  return ice->error;
}

xErrno xRtcIceRollback(xRtcIceTransport handle, uint64_t now, uint64_t generation) {
  Ice *ice = handle;
  if (!ice || now < ice->now || now == ICE_NEVER) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  if (ice->closed || !ice->current || ice->current->selected) return xErrno_InvalidState;
  if (ice->current->stats.generation != generation) return xErrno_NotFound;
  ice->now = now;
  if (ice->previous) iceCheckTimers(ice, ice->previous);
  IceGeneration *cancelled = ice->current;
  ice->current             = ice->previous;
  ice->previous            = NULL;
  IceEventNode **at        = &ice->first;
  ice->last                = NULL;
  while (*at) {
    IceEventNode *node = *at;
    if (node->generation == generation && !node->released_endpoint) {
      *at = node->next;
      --ice->event_count;
      free(node);
    } else {
      ice->last = node;
      at        = &node->next;
    }
  }
  iceFreeGeneration(ice, cancelled);
  if (ice->current) {
    iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_Selected,
                                 .generation = ice->current->stats.generation,
                                 .path       = ice->current->path});
  }
  return ice->error;
}

static xErrno addBinding(IceGeneration *gen, IceEndpoint *ep, const xRtcAddress *server) {
  if (ep->turn || ep->host.address.family != server->family || ep->closed) return xErrno_Ok;
  IceBinding *binding = calloc(1, sizeof(*binding));
  if (!binding) return xErrno_NoMemory;
  binding->endpoint = ep;
  binding->server   = *server;
  binding->next     = gen->bindings;
  gen->bindings     = binding;
  return xErrno_Ok;
}

static xErrno registerEndpoint(IceGeneration *gen, uint32_t id, bool birthday, IceEndpoint **out) {
  if (!id) return xErrno_InvalidArg;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next)
    if (ep->id == id) return xErrno_AlreadyExists;
  // After gathering, addBirthdayEndpoint admits only the negotiated number
  // of extra sockets. They never participate in interface or STUN gathering.
  if (!birthday && gen->endpoint_count >= ICE_MAX_GATHER_ENDPOINTS) return xErrno_Busy;
  IceEndpoint *ep = calloc(1, sizeof(*ep));
  if (!ep) return xErrno_NoMemory;
  ep->release = calloc(1, sizeof(*ep->release));
  if (!ep->release) {
    free(ep);
    return xErrno_NoMemory;
  }
  ep->id                         = id;
  ep->birthday                   = birthday;
  ep->release->generation        = gen->stats.generation;
  ep->release->released_endpoint = id;
  ++gen->endpoint_count;
  ep->next       = gen->endpoints;
  gen->endpoints = ep;
  *out           = ep;
  return xErrno_Ok;
}

static xErrno publishEndpoint(Ice *ice, IceGeneration *gen, IceEndpoint *ep) {
  iceEmitSignal(ice, gen, &ep->host);
  for (size_t i = 0; i < gen->server_count; ++i) {
    xErrno err = addBinding(gen, ep, &gen->servers[i]);
    if (err) return ice->error = err;
  }
  for (size_t i = 0; i < gen->stats.remote_candidates; ++i) {
    xErrno err = icePairRemote(gen, ep, &gen->candidates[i], false, NULL);
    if (err) return ice->error = err;
  }
  return ice->error;
}

static xErrno addEndpoint(Ice *ice, IceGeneration *gen, const xRtcIceInput *input) {
  if (!iceValidAddress(&input->address)) return xErrno_InvalidArg;
  if (ice->config.policy == xRtcIcePolicy_RelayOnly) return xErrno_NotSupported;
  IceEndpoint *ep;
  xErrno       err = registerEndpoint(gen, input->endpoint, false, &ep);
  if (err) return err;
  iceMakeCandidate(&ep->host, &input->address, xRtcIceCandidateType_Host,
                   (uint32_t)gen->endpoint_count - 1);
  return publishEndpoint(ice, gen, ep);
}

// A birthday socket has exactly one negotiated target. Publishing the socket
// or gathering on it would consume unrelated pairs and change the NAT mapping.
static xErrno addBirthdayEndpoint(IceGeneration *gen, const xRtcIceInput *input) {
  IceBirthday *plan = gen->birthday;
  if (!plan || !plan->unbound || gen->stats.state != xRtcIceState_Checking || plan->base->closed)
    return xErrno_InvalidState;
  if (!iceValidAddress(&input->address) || input->address.family != 4 ||
      memcmp(input->address.ip, plan->base->host.address.ip, 4))
    return xErrno_InvalidArg;
  if (gen->stats.pairs >= gen->max_pairs) return xErrno_Busy;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next)
    if (iceSameAddress(&input->address, &ep->host.address)) return xErrno_AlreadyExists;
  IceEndpoint *ep;
  xErrno       err = registerEndpoint(gen, input->endpoint, true, &ep);
  if (err) return err;
  iceMakeCandidate(&ep->host, &input->address, xRtcIceCandidateType_Host,
                   (uint32_t)gen->endpoint_count - 1);
  err = icePairRemote(gen, ep, plan->target, false, NULL);
  if (err) {
    // Registration is only committed when the pair owns the endpoint.
    gen->endpoints = ep->next;
    --gen->endpoint_count;
    free(ep->release);
    free(ep);
    return err;
  }
  --plan->unbound;
  return xErrno_Ok;
}

xErrno xRtcIceAddRelay(xRtcIceTransport handle, uint64_t now, const xRtcIceRelay *relay) {
  Ice *ice = handle;
  if (!ice || !relay || !iceValidAddress(&relay->server)) return xErrno_InvalidArg;
  xErrno err = iceAdvance(ice, now);
  if (err) return err;
  if (ice->config.policy == xRtcIcePolicy_DirectOnly) return xErrno_NotSupported;
  IceGeneration *gen = ice->current;
  if (gen->stats.generation != relay->generation) return xErrno_NotFound;
  if (gen->stats.gathering_done || gen->inputs_done) return xErrno_InvalidState;
  xRtcTurnConfig config = {.server = relay->server,
                           .transport =
                             relay->stream ? xRtcTurnTransport_Stream : xRtcTurnTransport_UDP};
  memcpy(config.username, relay->username, sizeof(config.username));
  memcpy(config.password, relay->password, sizeof(config.password));
  uint8_t      seed[XRTC_TURN_SEED_SIZE];
  xRtcTurn     turn = NULL;
  IceEndpoint *ep   = NULL;
  err               = iceRandom(gen, seed, sizeof(seed));
  if (!err) err = xRtcTurnCreate(&config, seed, &turn);
  if (!err) err = xRtcTurnStart(turn, now);
  if (!err) err = registerEndpoint(gen, relay->endpoint, false, &ep);
  if (err) {
    xRtcTurnDestroy(turn);
    return err;
  }
  ep->turn   = turn;
  ep->stream = relay->stream;
  ep->server = relay->server;
  ++gen->relay_count;
  return xErrno_Ok;
}

void iceActivateRelay(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcTurnEvent *event) {
  if (ep->host.address.family || gen->stats.gathering_done) return;
  iceMakeCandidate(&ep->host, &event->relayed, xRtcIceCandidateType_Relay,
                   (uint32_t)gen->endpoint_count - 1);
  if (ice->config.policy != xRtcIcePolicy_RelayOnly)
    ep->host.related = event->mapped;
  else {
    ep->host.related.family = event->relayed.family;
    ep->host.related.port   = 9;
  }
  publishEndpoint(ice, gen, ep);
  iceGatherProgress(ice, gen);
}

static xErrno addServer(Ice *ice, IceGeneration *gen, const xRtcAddress *addr) {
  if (ice->config.policy == xRtcIcePolicy_RelayOnly) return xErrno_NotSupported;
  if (!iceValidAddress(addr)) return xErrno_InvalidArg;
  for (size_t i = 0; i < gen->server_count; ++i)
    if (iceSameAddress(&gen->servers[i], addr)) return xErrno_Ok;
  if (gen->server_count >= ICE_MAX_SERVERS) return xErrno_Busy;
  gen->servers[gen->server_count++] = *addr;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
    xErrno err = addBinding(gen, ep, addr);
    if (err) return ice->error = err;
  }
  return xErrno_Ok;
}

void iceMap(Ice *ice, IceGeneration *gen, IceBinding *binding, const xRtcAddress *mapped) {
  if (!iceValidAddress(mapped) || mapped->family != binding->server.family) return;
  ++gen->stats.mappings;
  IceEndpoint *ep = binding->endpoint;
  if (!ep->has_mapping) {
    ep->mapping     = *mapped;
    ep->has_mapping = true;
  } else if (!iceSameAddress(&ep->mapping, mapped)) {
    gen->stats.mapping = xRtcIceMapping_Varies;
  } else if (gen->stats.mapping == xRtcIceMapping_Unknown) {
    gen->stats.mapping = xRtcIceMapping_Consistent;
  }
  if (iceSameAddress(&ep->host.address, mapped)) {
    binding->candidate = ep->host;
    return;
  }
  for (IceBinding *b = gen->bindings; b; b = b->next) {
    if (b->endpoint != ep || !iceSameAddress(&b->candidate.address, mapped)) continue;
    // Keep repeated observations for mapping analysis, but signal the address once.
    if (gen->birthday) binding->candidate = b->candidate;
    return;
  }
  xRtcIceCandidate candidate;
  iceMakeCandidate(&candidate, mapped, xRtcIceCandidateType_ServerReflexive,
                   (uint32_t)gen->server_count + gen->stats.mappings);
  candidate.related  = binding->endpoint->host.address;
  binding->candidate = candidate;
  iceEmitSignal(ice, gen, &candidate);
}

xErrno xRtcIceHandleEvent(xRtcIceTransport handle, uint64_t now, const xRtcIceInput *input) {
  Ice *ice = handle;
  if (!ice || !input || now < ice->now || now == ICE_NEVER) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  // A final Refresh(0) may need a writable notification after a generation
  // is retired, including while the transport itself is closing.
  if (input->kind == xRtcIceInputKind_Writable || input->kind == xRtcIceInputKind_EndpointClosed) {
    IceEndpoint **slot = &ice->retired;
    while (*slot) {
      IceEndpoint *ep = *slot;
      if (ep->id == input->endpoint && ep->release->generation == input->generation) {
        ice->now = now;
        if (input->kind == xRtcIceInputKind_Writable) {
          ep->blocked = false;
          return xRtcTurnHandleWritable(ep->turn, now);
        }
        *slot = ep->next;
        iceReleaseEndpoint(ice, ep);
        free(ep);
        return xErrno_Ok;
      }
      slot = &ep->next;
    }
    if (ice->closed || !ice->current) return xErrno_NotFound;
  }
  xErrno err = iceAdvance(ice, now);
  if (err) return err;
  IceGeneration *gen = iceGeneration(ice, input->generation);
  if (!gen || gen->stats.state == xRtcIceState_Failed) return xErrno_NotFound;
  if (input->kind == xRtcIceInputKind_BirthdayEndpoint) return addBirthdayEndpoint(gen, input);
  if (input->kind == xRtcIceInputKind_Writable || input->kind == xRtcIceInputKind_EndpointClosed) {
    IceEndpoint *ep = iceEndpoint(gen, input->endpoint);
    if (!ep) return xErrno_NotFound;
    if (input->kind == xRtcIceInputKind_Writable) {
      ep->blocked = false;
      if (ep->turn) xRtcTurnHandleWritable(ep->turn, now);
      iceWritable(ice);
    } else {
      iceReleaseEndpoint(ice, ep);
      if (gen->selected == ep)
        iceFail(ice, gen, xErrno_SysError);
      else
        iceCheckTimers(ice, gen);
    }
    return ice->error;
  }
  if (gen->inputs_done || gen->stats.gathering_done) return xErrno_InvalidState;
  switch (input->kind) {
  case xRtcIceInputKind_Endpoint:
    return addEndpoint(ice, gen, input);
  case xRtcIceInputKind_StunServer:
    return addServer(ice, gen, &input->address);
  case xRtcIceInputKind_GatherDone:
    gen->inputs_done = true;
    iceGatherProgress(ice, gen);
    if (ice->config.policy == xRtcIcePolicy_RelayOnly && !gen->relay_count)
      iceFail(ice, gen, xErrno_NotFound);
    return ice->error;
  default:
    return xErrno_InvalidArg;
  }
}

static bool validCredential(const char *s, size_t minimum) {
  for (size_t i = 0; i <= XRTC_ICE_CREDENTIAL_MAX; ++i) {
    char c = s[i];
    if (!c) return i >= minimum;
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' ||
          c == '/'))
      return false;
  }
  return false;
}

xErrno xRtcIceApplyRemoteSignal(xRtcIceTransport handle, uint64_t now,
                                const xRtcIceSignal *signal) {
  Ice *ice = handle;
  if (!signal || !validCredential(signal->ufrag, 4)) return xErrno_InvalidArg;
  xErrno err = iceAdvance(ice, now);
  if (err) return err;
  IceGeneration *gen = ice->current;
  if (gen->stats.state == xRtcIceState_Failed) return xErrno_InvalidState;
  if (signal->kind == xRtcIceSignalKind_Credentials) {
    if (!validCredential(signal->password, 22)) return xErrno_InvalidArg;
    if (ice->previous && !strcmp(signal->ufrag, ice->previous->remote.ufrag))
      return xErrno_NotFound;
    if (gen->remote.ufrag[0]) {
      if (strcmp(signal->ufrag, gen->remote.ufrag)) return xErrno_NotFound;
      return strcmp(signal->password, gen->remote.password) ? xErrno_InvalidArg : xErrno_Ok;
    }
    if (gen->early_ufrag[0] && strcmp(signal->ufrag, gen->early_ufrag)) {
      // An authenticated check can precede the SDP answer. It is eligible
      // for nomination only under the credentials it actually named.
      for (IcePair *pair = gen->pairs; pair; pair = pair->next) {
        pair->nominated = false;
        pair->triggered = false;
        pair->failed    = true;
      }
    }
    gen->remote         = *signal;
    gen->check_deadline = iceAfter(now, ice->config.check_timeout_ms * ICE_MS);
    return xErrno_Ok;
  }
  if (strcmp(signal->ufrag, gen->remote.ufrag)) return xErrno_NotFound;
  if (signal->kind == xRtcIceSignalKind_End) {
    if (gen->stats.remote_done) return xErrno_Ok;
    gen->stats.remote_done = true;
    if (gen->stats.gathering_done) icePairPortHints(ice, gen);
    return ice->error;
  }
  if (signal->kind == xRtcIceSignalKind_Birthday) return iceQueueBirthday(gen, &signal->birthday);
  if (signal->kind != xRtcIceSignalKind_Candidate) return xErrno_InvalidArg;
  if (gen->stats.remote_done || gen->selected) return xErrno_Ok;
  const xRtcIceCandidate *cand = &signal->candidate;
  // Older native peers can still send the retired standalone port hint.
  // Ignore it like an unknown SDP extension, never as an ordinary candidate.
  if (cand->type == ICE_RETIRED_PORT_HINT) return xErrno_Ok;
  if (!iceValidAddress(&cand->address) || !cand->priority || cand->priority > INT32_MAX ||
      cand->type < xRtcIceCandidateType_Host || cand->type > xRtcIceCandidateType_PredictedPort ||
      !memchr(cand->foundation, 0, sizeof(cand->foundation)))
    return xErrno_InvalidArg;
  if (icePortHint(cand->type)) return iceQueuePortHint(ice, gen, cand);
  for (size_t i = 0; i < gen->stats.remote_candidates; ++i)
    if (iceSameAddress(&gen->candidates[i].address, &cand->address)) return xErrno_Ok;
  if (gen->stats.remote_candidates >= ICE_MAX_CANDIDATES) return xErrno_Busy;
  if (gen->stats.remote_candidates == gen->candidate_capacity) {
    size_t            cap = gen->candidate_capacity ? gen->candidate_capacity * 2 : 4;
    xRtcIceCandidate *p   = realloc(gen->candidates, cap * sizeof(*p));
    if (!p) return xErrno_NoMemory;
    gen->candidates         = p;
    gen->candidate_capacity = cap;
  }
  gen->candidates[gen->stats.remote_candidates++] = *cand;
  for (IceEndpoint *ep = gen->endpoints; ep; ep = ep->next) {
    err = icePairRemote(gen, ep, cand, false, NULL);
    if (err) return ice->error = err;
  }
  return xErrno_Ok;
}

xErrno xRtcIcePollEvent(xRtcIceTransport handle, xRtcIceEvent *out) {
  Ice *ice = handle;
  if (!ice || !out) return xErrno_InvalidArg;
  if (ice->pending.kind) return xErrno_Busy;
  IceEventNode *node = ice->first;
  if (!node) {
    if (ice->error) return ice->error;
    return ice->birthday_limit ? icePollBirthday(ice, out) : xErrno_Again;
  }
  if (node->released_endpoint) {
    *out = (xRtcIceEvent){.kind       = xRtcIceEventKind_Release,
                          .generation = node->generation,
                          .endpoint   = node->released_endpoint};
    --ice->release_count;
  } else {
    *out = *node->value;
    --ice->event_count;
  }
  ice->first = node->next;
  if (!ice->first) ice->last = NULL;
  free(node);
  return xErrno_Ok;
}

xErrno xRtcIceGetStats(xRtcIceTransport handle, xRtcIceStats *out) {
  Ice *ice = handle;
  if (!ice || !out) return xErrno_InvalidArg;
  if (ice->current)
    *out = ice->current->stats;
  else
    *out = (xRtcIceStats){.state = ice->closed ? xRtcIceState_Closed : xRtcIceState_New};
  const IceGeneration *active = iceActive(ice);
  out->write_blocked          = active && active->selected && active->selected->blocked;
  out->last_consent_lost      = ice->last_consent_lost;
  return xErrno_Ok;
}

xErrno xRtcIceGetSelectedPath(xRtcIceTransport handle, xRtcIcePath *out) {
  Ice *ice = handle;
  if (!ice || !out) return xErrno_InvalidArg;
  IceGeneration *gen = iceActive(ice);
  if (!gen || !gen->selected || ice->now >= gen->consent_expiry) return xErrno_Again;
  *out = gen->path;
  return xErrno_Ok;
}

xErrno xRtcIceClose(xRtcIceTransport handle) {
  Ice *ice = handle;
  if (!ice) return xErrno_InvalidArg;
  if (ice->closed) return xErrno_Ok;
  if (ice->pending.kind) return xErrno_Busy;
  ice->closed = true;
  iceFreeGeneration(ice, ice->current);
  iceFreeGeneration(ice, ice->previous);
  ice->current = ice->previous = NULL;
  iceClearQueue(&ice->incoming);
  iceClearQueue(&ice->outgoing);
  iceEmit(ice, &(xRtcIceEvent){.kind       = xRtcIceEventKind_State,
                               .state      = xRtcIceState_Closed,
                               .generation = ice->generation_id});
  return ice->error;
}

void xRtcIceDestroy(xRtcIceTransport handle) {
  Ice *ice = handle;
  if (!ice) return;
  iceFreeGeneration(ice, ice->current);
  iceFreeGeneration(ice, ice->previous);
  while (ice->retired)
    iceFinishRelease(ice);
  iceClearQueue(&ice->incoming);
  iceClearQueue(&ice->outgoing);
  while (ice->first) {
    IceEventNode *event = ice->first;
    ice->first          = event->next;
    free(event);
  }
  free(ice);
}
