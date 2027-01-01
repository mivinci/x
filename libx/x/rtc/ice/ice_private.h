/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_ICE_PRIVATE_H
#define XRTC_ICE_PRIVATE_H

#include "candidate_private.h"

#include "../ice.h"
#include "../stun/stun_private.h"
#include "../turn/turn_private.h"

#define ICE_MS                   UINT64_C(1000000)
#define ICE_NEVER                UINT64_MAX
#define ICE_CONSENT_LIFETIME     (30000 * ICE_MS)
#define ICE_CANDIDATE_GRACE      (3000 * ICE_MS)
#define ICE_PACING               (50 * ICE_MS)
#define ICE_INITIAL_RTO          (500 * ICE_MS)
#define ICE_MAX_GATHER_ENDPOINTS 64
#define ICE_DEFAULT_PAIRS        100
#define ICE_MAX_SERVERS          16
#define ICE_MAX_CANDIDATES       512
#define ICE_MAX_CONTROL          128
#define ICE_MAX_EVENTS           1024
#define ICE_MAX_CONSENTS         8
#define ICE_STUN_BUFFER          640

typedef struct IceEventNode {
  struct IceEventNode *next;
  uint64_t             generation;
  uint32_t             released_endpoint; // Nonzero Release nodes need no payload.
  xRtcIceEvent         value[];
} IceEventNode;

typedef struct IceData {
  struct IceData *next;
  size_t          size;
  uint8_t         data[];
} IceData;

typedef struct {
  IceData *first;
  IceData *last;
  size_t   size;
} IceQueue;

typedef struct {
  uint8_t bytes[32];
  size_t  offset;
} IcePortSampler;

typedef struct IceEndpoint {
  struct IceEndpoint *next;
  uint32_t            id;
  xRtcIceCandidate    host;
  bool                blocked;
  bool                closed;
  bool                birthday;
  xRtcTurn            turn;
  bool                stream;
  uint32_t            refreshes;
  xRtcAddress         server;
  xRtcAddress         mapping;
  bool                has_mapping;
  unsigned            binding_count;
  IceEventNode       *release;
} IceEndpoint;

typedef struct {
  uint8_t  id[RTC_STUN_ID];
  unsigned sends;
  uint64_t due;
  bool     prepared;
} IceTransaction;

typedef struct IceBinding {
  struct IceBinding *next;
  IceEndpoint       *endpoint;
  xRtcAddress        server;
  IceTransaction     tx;
  unsigned           send_order;
  xRtcIceCandidate   candidate;
  bool               done;
} IceBinding;

typedef struct IcePair {
  struct IcePair  *next;
  IceEndpoint     *endpoint;
  xRtcIceCandidate remote;
  xRtcIceCandidate mapped;
  IceTransaction   tx;
  uint64_t         last_response;
  uint8_t          cancelled_id[RTC_STUN_ID];
  uint64_t         cancelled_until;
  bool             triggered;
  bool             valid;
  bool             failed;
  bool             nominated;
  bool             nominating;
  bool             sent_controlling;
  bool             waiting_permission;
  bool             speculative;
} IcePair;

typedef struct IceReply {
  struct IceReply *next;
  IceEndpoint     *endpoint;
  xRtcAddress      destination;
  size_t           size;
  uint8_t          data[128];
} IceReply;

typedef struct {
  uint8_t id[RTC_STUN_ID];
  bool    pending;
} IceConsent;

// The offer and binding requests belong to one generation. Only the local
// endpoint with the advertised observation can participate in this plan.
typedef struct {
  IceEndpoint            *base;
  const xRtcIceCandidate *target; // The remote candidate array is sealed at End.
  xRtcIceBirthday         remote;
  IcePortSampler          sampler;
  uint64_t                due;
  uint32_t                limit;       // Local offer, then the negotiated limit.
  uint32_t                issued;      // Distinct targets or binding grants, across all batches.
  uint32_t                cursor;      // Next proposal or draw on the stable side.
  uint32_t                predictions; // Earlier checks offered to the stable peer.
  uint32_t                unbound;     // Outstanding sockets in the current grant.
  bool                    bind_pending;
  bool                    varies;
} IceBirthday;

typedef struct {
  xRtcIceStats         stats;
  struct IcePortHints *hints;
  IceBirthday         *birthday;
  xRtcIceSignal        local;
  xRtcIceSignal        remote;
  char                 early_ufrag[XRTC_ICE_CREDENTIAL_MAX + 1];
  uint8_t              seed[XRTC_ICE_SEED_SIZE];
  uint64_t             counter;
  uint64_t             tie_breaker;
  uint64_t             gather_deadline;
  uint64_t             check_deadline;
  uint64_t             next_check;
  uint64_t             prefer_until;
  uint64_t             retire_at;
  bool                 inputs_done;
  IceEndpoint         *endpoints;
  size_t               endpoint_count;
  size_t               relay_count;
  xRtcAddress          servers[ICE_MAX_SERVERS];
  size_t               server_count;
  IceBinding          *bindings;
  xRtcIceCandidate    *candidates;
  size_t               candidate_capacity;
  IcePair             *pairs;
  uint32_t             max_pairs;
  IceReply            *replies;
  IceReply            *reply_tail;
  size_t               reply_count;
  IceEndpoint         *selected;
  xRtcIcePath          path;
  uint64_t             consent_expiry;
  uint64_t             next_consent;
  IceConsent           consents[ICE_MAX_CONSENTS];
  size_t               consent_index;
  IceTransaction       consent_tx;
} IceGeneration;

typedef enum {
  IceWriteNone,
  IceWriteReply,
  IceWriteBinding,
  IceWriteCheck,
  IceWriteConsent,
  IceWriteData,
  IceWriteTurn,
  IceWriteRelease,
} IceWriteKind;

typedef struct {
  IceWriteKind   kind;
  IceGeneration *generation;
  IceEndpoint   *endpoint;
  IcePair       *pair;
  IceBinding    *binding;
  IceReply      *reply;
  uint64_t       turn_id;
  uint8_t        buffer[ICE_STUN_BUFFER];
} IcePending;

typedef struct {
  xRtcIceConfig  config;
  uint32_t       prediction_limit;
  uint32_t       birthday_limit;
  uint64_t       now;
  uint64_t       generation_id;
  uint64_t       last_consent_lost;
  uint64_t       write_id;
  bool           closed;
  bool           write_waiter;
  IceGeneration *current;
  IceGeneration *previous;
  IceEndpoint   *retired;
  IcePending     pending;
  IceQueue       incoming;
  IceQueue       outgoing;
  IceEventNode  *first;
  IceEventNode  *last;
  size_t         event_count;
  size_t         release_count;
  xErrno         error;
} Ice;

static inline uint64_t iceAfter(uint64_t now, uint64_t duration) {
  return duration >= ICE_NEVER - now ? ICE_NEVER - 1 : now + duration;
}

static inline void iceEarlier(uint64_t *deadline, uint64_t candidate) {
  if (candidate < *deadline) *deadline = candidate;
}

static inline bool icePortsEnabled(const Ice *ice) {
  return ice->prediction_limit || ice->birthday_limit;
}

// An explicit checklist limit always includes every kind of check. With
// automatic sizing only a negotiated birthday plan can add capacity.
static inline uint32_t iceBirthdayRoom(const Ice *ice, const IceGeneration *gen) {
  uint32_t room = gen->max_pairs - gen->stats.pairs;
  return ice->config.max_pairs && room < ice->birthday_limit ? room : ice->birthday_limit;
}

static inline IceGeneration *iceActive(Ice *ice) {
  return ice->previous ? ice->previous : ice->current;
}

static inline IceGeneration *iceGeneration(Ice *ice, uint64_t id) {
  if (ice->current && ice->current->stats.generation == id) return ice->current;
  if (ice->previous && ice->previous->stats.generation == id) return ice->previous;
  return NULL;
}

static inline bool iceControlling(const IceGeneration *gen) {
  return gen->stats.role == xRtcIceRole_Controlling;
}

XCAPI_LOCAL(xErrno) iceRandom(IceGeneration *gen, uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) iceSampleBirthdayPort(IceGeneration *gen, uint16_t *port);
XCAPI_LOCAL(IceEndpoint *) iceEndpoint(IceGeneration *gen, uint32_t id);
XCAPI_LOCAL(void) iceEmit(Ice *ice, const xRtcIceEvent *event);
XCAPI_LOCAL(void) iceState(Ice *ice, IceGeneration *gen, xRtcIceState state, xErrno error);
XCAPI_LOCAL(void) iceFinishGathering(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(void) iceGatherProgress(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(void)
iceEmitSignal(Ice *ice, IceGeneration *gen, const xRtcIceCandidate *candidate);
XCAPI_LOCAL(void) icePublishPortHints(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(xErrno)
iceQueuePortHint(Ice *ice, IceGeneration *gen, const xRtcIceCandidate *hint);
XCAPI_LOCAL(void) icePairPortHints(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(xErrno)
icePairPort(IceGeneration *gen, IceEndpoint *endpoint, const xRtcAddress *address, uint32_t index);
XCAPI_LOCAL(xErrno) iceQueueBirthday(IceGeneration *gen, const xRtcIceBirthday *offer);
XCAPI_LOCAL(void) icePlanBirthday(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(void) iceAdvanceBirthday(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(xErrno) icePollBirthday(Ice *ice, xRtcIceEvent *out);
XCAPI_LOCAL(void) iceFail(Ice *ice, IceGeneration *gen, xErrno error);
XCAPI_LOCAL(void) iceSelect(Ice *ice, IceGeneration *gen, IcePair *pair);
XCAPI_LOCAL(void) icePruneUnselected(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(xErrno) iceAdvance(Ice *ice, uint64_t now);
XCAPI_LOCAL(void) iceFreeGeneration(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(void) iceReleaseEndpoint(Ice *ice, IceEndpoint *ep);
XCAPI_LOCAL(void)
iceActivateRelay(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcTurnEvent *event);
XCAPI_LOCAL(xErrno) iceRelayTick(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(xErrno)
iceRelayInput(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) icePollRelay(Ice *ice, IceGeneration *gen, xRtcIceWrite *out);
XCAPI_LOCAL(xErrno) iceWrapRelay(Ice *ice, xRtcIceWrite *out);
XCAPI_LOCAL(xErrno)
iceReceive(Ice *ice, IceGeneration *gen, IceEndpoint *ep, const xRtcAddress *source,
           const uint8_t *data, size_t size);
XCAPI_LOCAL(xErrno) icePollRelease(Ice *ice, xRtcIceWrite *out);
XCAPI_LOCAL(void) iceFinishRelease(Ice *ice);
XCAPI_LOCAL(void) iceClearQueue(IceQueue *q);
XCAPI_LOCAL(void) iceWritable(Ice *ice);
XCAPI_LOCAL(void)
iceMap(Ice *ice, IceGeneration *gen, IceBinding *binding, const xRtcAddress *mapped);
XCAPI_LOCAL(void)
iceMakeCandidate(xRtcIceCandidate *out, const xRtcAddress *address, xRtcIceCandidateType type,
                 uint32_t index);
XCAPI_LOCAL(xErrno)
icePairRemote(IceGeneration *gen, IceEndpoint *endpoint, const xRtcIceCandidate *candidate,
              bool triggered, IcePair **out);
XCAPI_LOCAL(void) iceCheckTimers(Ice *ice, IceGeneration *gen);
XCAPI_LOCAL(uint64_t) iceNextDeadline(const IceGeneration *gen);
XCAPI_LOCAL(xErrno) icePollControl(Ice *ice, IceGeneration *gen, xRtcIceWrite *out);
XCAPI_LOCAL(xErrno)
iceReceiveStun(Ice *ice, IceGeneration *gen, IceEndpoint *endpoint, const xRtcAddress *source,
               const StunMessage *msg);
XCAPI_LOCAL(void) iceControlResult(Ice *ice, IcePending *pending, xErrno status);
XCAPI_LOCAL(void) iceScheduleConsent(Ice *ice, IceGeneration *gen);

#endif /* XRTC_ICE_PRIVATE_H */
