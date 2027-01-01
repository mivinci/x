/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "turn_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/crypto/md5.h>
#include <x/crypto/sha256.h>
#include <x/rtc/stun/stun_private.h>

#define TURN_MS     UINT64_C(1000000)
#define TURN_SECOND (1000 * TURN_MS)
#define TURN_NEVER  UINT64_MAX
#define TURN_CONTROL_MAX \
  (RTC_STUN_HEADER + XRTC_TURN_CREDENTIAL_MAX + XRTC_TURN_REALM_MAX + XRTC_TURN_NONCE_MAX + 128)

enum {
  TURN_ALLOCATE   = 0x0003,
  TURN_REFRESH    = 0x0004,
  TURN_PERMISSION = 0x0008,
  TURN_BIND       = 0x0009,
  TURN_SEND       = 0x0016,
  TURN_DATA       = 0x0017,
  TURN_SUCCESS    = 0x0100,
  TURN_ERROR      = 0x0110,
};

enum {
  TURN_CHANNEL_NUMBER      = 0x000c,
  TURN_LIFETIME            = 0x000d,
  TURN_XOR_PEER            = 0x0012,
  TURN_PAYLOAD             = 0x0013,
  TURN_REALM               = 0x0014,
  TURN_NONCE               = 0x0015,
  TURN_XOR_RELAYED         = 0x0016,
  TURN_REQUESTED_FAMILY    = 0x0017,
  TURN_REQUESTED_TRANSPORT = 0x0019,
};

typedef struct TurnRequest TurnRequest;

// Each allocation, IP permission or channel can have one outstanding request.
// A pending renewal owns its slot even when the previous grant has expired.
typedef struct {
  TurnRequest *pending;
  uint64_t     expires;
  uint64_t     refresh;
  xRtcAddress  peer;
  uint16_t     number;
  xErrno       failure;
} TurnLease;

struct TurnRequest {
  TurnRequest *next;
  TurnLease   *lease;
  uint16_t     method;
  bool         authenticated;
  bool         retried;
  unsigned     sends;
  uint64_t     timeout;
  uint64_t     retry; // Zero when ready to submit, TURN_NEVER on a reliable stream.
  uint64_t     id;
  size_t       size;
  uint8_t      data[TURN_CONTROL_MAX];
};

typedef struct TurnPacket {
  struct TurnPacket *next;
  xRtcAddress        peer;
  uint16_t           channel;
  uint64_t           id;
  size_t             size;
  uint8_t            data[];
} TurnPacket;

typedef struct {
  TurnPacket *first;
  TurnPacket *last;
  size_t      count;
} TurnQueue;

typedef struct {
  xRtcTurnConfig config;
  xRtcTurnState  state;
  xErrno         error;
  xRtcAddress    relayed;
  xRtcAddress    mapped;
  uint32_t       lifetime;
  uint8_t        seed[XRTC_TURN_SEED_SIZE];
  uint64_t       counter;
  uint8_t        key[XCRYPTO_MD5_DIGEST_SIZE];
  uint8_t        realm[XRTC_TURN_REALM_MAX];
  uint8_t        nonce[XRTC_TURN_NONCE_MAX];
  size_t         realm_size;
  size_t         nonce_size;

  TurnLease     allocation;
  TurnLease     permissions[XRTC_TURN_PERMISSIONS];
  TurnLease     channels[XRTC_TURN_CHANNELS];
  uint16_t      next_channel;
  TurnRequest  *requests;
  TurnRequest **tail;
  size_t        in_flight;
  uint64_t      deadline; // Zero invalidates the cache after a control state change.
  TurnQueue     writes;
  TurnQueue     reads;
  TurnPacket   *borrowed;
  uint64_t      write_id;
  uint32_t      refreshes;
  uint64_t      active_id;
  TurnRequest  *active_request;
  bool          blocked;

  // Allocated, Failed and Closed can each occur at most once, in that order.
  xRtcTurnEvent events[3];
  size_t        emitted;
  size_t        polled;
  uint8_t      *stream;
  size_t        used;
  size_t        capacity;
} Turn;

static uint64_t turnAfter(uint64_t now, uint64_t duration) {
  return duration >= TURN_NEVER - now ? TURN_NEVER - 1 : now + duration;
}

static void turnEarlier(uint64_t *deadline, uint64_t at) {
  if (at < *deadline) *deadline = at;
}

static size_t turnPadded(size_t length) {
  return (length + 3) & ~(size_t)3;
}

static bool turnSameHost(const xRtcAddress *a, const xRtcAddress *b) {
  return a->family == b->family && !memcmp(a->ip, b->ip, a->family == 4 ? 4 : 16);
}

static bool turnValidAddress(const xRtcAddress *address) {
  if (!address || !address->port) return false;
  if (address->family == 4) return !address->scope && address->ip[0] && address->ip[0] < 224;
  static const uint8_t zero[16] = {0};
  return address->family == 6 && address->ip[0] != 0xff && memcmp(address->ip, zero, 16);
}

static TurnLease *turnPermission(Turn *turn, const xRtcAddress *peer) {
  for (size_t i = 0; i < XRTC_TURN_PERMISSIONS; ++i) {
    TurnLease *permission = &turn->permissions[i];
    if (turnSameHost(&permission->peer, peer)) return permission;
  }
  return NULL;
}

static TurnLease *turnChannel(Turn *turn, const xRtcAddress *peer) {
  for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    TurnLease *channel = &turn->channels[i];
    if (channel->peer.port == peer->port && channel->peer.scope == peer->scope &&
        turnSameHost(&channel->peer, peer))
      return channel;
  }
  return NULL;
}

static TurnLease *turnReserve(TurnLease *leases, size_t count, const xRtcAddress *peer) {
  TurnLease *slot = NULL;
  for (size_t i = 0; i < count; ++i) {
    if (!leases[i].peer.family) {
      slot = &leases[i];
      break;
    }
    if (leases[i].failure) slot = &leases[i];
  }
  if (slot) *slot = (TurnLease){.peer = *peer};
  return slot;
}

static bool turnHasBind(const Turn *turn, const TurnLease *permission, bool pending_only) {
  for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    const TurnLease *channel = &turn->channels[i];
    if ((!pending_only || channel->pending) && turnSameHost(&channel->peer, &permission->peer))
      return true;
  }
  return false;
}

static bool turnReady(Turn *turn, uint64_t now, const xRtcAddress *peer) {
  if (turn->state != xRtcTurnState_Allocated || turn->allocation.expires <= now) return false;
  TurnLease *permission = turnPermission(turn, peer);
  return permission && permission->expires > now;
}

static void turnPush(TurnQueue *queue, TurnPacket *packet) {
  if (queue->last)
    queue->last->next = packet;
  else
    queue->first = packet;
  queue->last = packet;
  ++queue->count;
}

static TurnPacket *turnPop(TurnQueue *queue) {
  TurnPacket *packet = queue->first;
  queue->first       = packet->next;
  if (!queue->first) queue->last = NULL;
  --queue->count;
  return packet;
}

static void turnEmit(Turn *turn, xRtcTurnState state, xErrno error) {
  turn->state            = state;
  turn->error            = error;
  xRtcTurnEventKind kind = xRtcTurnEventKind_Allocated;
  if (state == xRtcTurnState_Closed) kind = xRtcTurnEventKind_Closed;
  if (state == xRtcTurnState_Failed) kind = xRtcTurnEventKind_Failed;
  turn->events[turn->emitted++] = (xRtcTurnEvent){
    .kind     = kind,
    .state    = state,
    .error    = error,
    .relayed  = turn->relayed,
    .mapped   = turn->mapped,
    .lifetime = turn->lifetime,
  };
}

static void turnClear(Turn *turn) {
  while (turn->requests) {
    TurnRequest *request = turn->requests;
    turn->requests       = request->next;
    free(request);
  }
  turn->tail       = &turn->requests;
  turn->in_flight  = 0;
  turn->deadline   = TURN_NEVER;
  turn->blocked    = false;
  turn->allocation = (TurnLease){0};
  memset(turn->permissions, 0, sizeof(turn->permissions));
  memset(turn->channels, 0, sizeof(turn->channels));
  while (turn->writes.first)
    free(turnPop(&turn->writes));
  while (turn->reads.first)
    free(turnPop(&turn->reads));
  free(turn->borrowed);
  turn->borrowed = NULL;
  turn->used     = 0;
}

static void turnFail(Turn *turn, xErrno error) {
  turnClear(turn);
  turnEmit(turn, xRtcTurnState_Failed, error);
}

static xErrno turnTransactionId(Turn *turn, uint8_t id[RTC_STUN_ID]) {
  if (turn->counter == UINT64_MAX) return xErrno_InvalidState;
  uint8_t input[XRTC_TURN_SEED_SIZE + 28] = {0};
  memcpy(input, turn->seed, sizeof(turn->seed));
  uint8_t *suffix = input + sizeof(turn->seed);
  suffix[0]       = (uint8_t)turn->config.transport;
  suffix[1]       = turn->config.server.family;
  stunPut16(suffix + 2, turn->config.server.port);
  memcpy(suffix + 4, turn->config.server.ip, suffix[1] == 4 ? 4 : 16);
  ++turn->counter;
  stunPut32(suffix + 20, (uint32_t)(turn->counter >> 32));
  stunPut32(suffix + 24, (uint32_t)turn->counter);
  uint8_t digest[XCRYPTO_SHA256_DIGEST_SIZE];
  xErrno  err = xSha256(input, sizeof(input), digest);
  if (!err) memcpy(id, digest, RTC_STUN_ID);
  return err;
}

static xErrno turnChallenge(Turn *turn, const StunMessage *msg) {
  StunAttr realm = rtcStunFind(msg, TURN_REALM);
  StunAttr nonce = rtcStunFind(msg, TURN_NONCE);
  if (!realm.size || realm.size > sizeof(turn->realm) || !nonce.size ||
      nonce.size > sizeof(turn->nonce))
    return xErrno_InvalidArg;
  if (turn->realm_size) {
    if (realm.size != turn->realm_size || memcmp(turn->realm, realm.data, realm.size))
      return xErrno_InvalidArg;
  } else {
    const xRtcTurnConfig *config   = &turn->config;
    size_t                user     = strlen(config->username);
    size_t                password = strlen(config->password);
    uint8_t               text[2 * XRTC_TURN_CREDENTIAL_MAX + XRTC_TURN_REALM_MAX + 2];
    memcpy(text, config->username, user);
    text[user] = ':';
    memcpy(text + user + 1, realm.data, realm.size);
    text[user + 1 + realm.size] = ':';
    memcpy(text + user + 2 + realm.size, config->password, password);
    xErrno err = xMd5(text, user + realm.size + password + 2, turn->key);
    if (err) return err;
    memcpy(turn->realm, realm.data, realm.size);
    turn->realm_size = realm.size;
  }
  memcpy(turn->nonce, nonce.data, nonce.size);
  turn->nonce_size = nonce.size;
  return xErrno_Ok;
}

static xErrno turnEncodeRequest(Turn *turn, TurnRequest *request, bool release) {
  uint8_t id[RTC_STUN_ID];
  xErrno  err = turnTransactionId(turn, id);
  if (err) return err;
  StunWriter writer;
  rtcStunBegin(&writer, request->data, sizeof(request->data), request->method, id);
  if (request->method == TURN_ALLOCATE) {
    const uint8_t udp[4] = {17};
    rtcStunAdd(&writer, TURN_REQUESTED_TRANSPORT, udp, sizeof(udp));
    if (turn->config.server.family == 6) {
      const uint8_t ipv6[4] = {2};
      rtcStunAdd(&writer, TURN_REQUESTED_FAMILY, ipv6, sizeof(ipv6));
    }
  } else if (request->method == TURN_REFRESH) {
    uint8_t seconds[4];
    stunPut32(seconds, release ? 0 : turn->lifetime);
    rtcStunAdd(&writer, TURN_LIFETIME, seconds, sizeof(seconds));
  } else {
    if (request->method == TURN_BIND) {
      uint8_t number[4] = {0};
      stunPut16(number, request->lease->number);
      rtcStunAdd(&writer, TURN_CHANNEL_NUMBER, number, sizeof(number));
    }
    rtcStunAddAddress(&writer, TURN_XOR_PEER, &request->lease->peer);
  }
  request->authenticated = turn->nonce_size != 0;
  if (request->authenticated) {
    rtcStunAdd(&writer, RTC_USERNAME, turn->config.username, strlen(turn->config.username));
    rtcStunAdd(&writer, TURN_REALM, turn->realm, turn->realm_size);
    rtcStunAdd(&writer, TURN_NONCE, turn->nonce, turn->nonce_size);
  }
  err = rtcStunFinish(&writer, request->authenticated ? turn->key : NULL, sizeof(turn->key));
  if (!err) request->size = writer.size;
  return err;
}

static void turnEnqueue(Turn *turn, TurnRequest *request) {
  turn->deadline          = 0;
  *turn->tail             = request;
  turn->tail              = &request->next;
  request->lease->pending = request;
}

static xErrno turnBegin(Turn *turn, TurnLease *lease, uint16_t method) {
  TurnRequest *request = calloc(1, sizeof(*request));
  if (!request) return xErrno_NoMemory;
  request->lease  = lease;
  request->method = method;
  turnEnqueue(turn, request);
  return xErrno_Ok;
}

static void turnRemove(Turn *turn, TurnRequest *request) {
  turn->deadline     = 0;
  TurnRequest **link = &turn->requests;
  while (*link != request)
    link = &(*link)->next;
  *link = request->next;
  if (!*link) turn->tail = link;
  if (request->sends && request->lease != &turn->allocation) --turn->in_flight;
  request->lease->pending = NULL;
  free(request);
}

// Invalidate queued envelopes at the end of a grant. A new permission for
// the same host must never authorize an old, backpressured datagram.
static void turnEndLease(Turn *turn, TurnLease *lease) {
  TurnQueue keep = {0};
  while (turn->writes.first) {
    TurnPacket *packet = turnPop(&turn->writes);
    bool        match =
      lease->number ? packet->channel == lease->number : turnSameHost(&packet->peer, &lease->peer);
    if (match)
      free(packet);
    else {
      packet->next = NULL;
      turnPush(&keep, packet);
    }
  }
  turn->writes   = keep;
  lease->expires = 0;
  if (lease->pending) return;
  TurnLease *permission = lease;
  if (lease->number) {
    permission = turnPermission(turn, &lease->peer);
    *lease     = (TurnLease){0};
  }
  if (permission && !permission->expires && !permission->pending &&
      !turnHasBind(turn, permission, false))
    *permission = (TurnLease){0};
}

static void turnReject(Turn *turn, TurnRequest *request, xErrno error) {
  TurnLease *lease = request->lease;
  if (lease == &turn->allocation) {
    turnFail(turn, error);
    return;
  }
  // ICE polls HandlePermission while waiting. Report a failed creation once
  // instead of starting another transaction on every tick for a denied IP.
  bool        creating = request->method == TURN_PERMISSION && !lease->expires;
  xRtcAddress peer     = lease->peer;
  turnRemove(turn, request);
  turnEndLease(turn, lease);
  if (creating && !lease->peer.family) *lease = (TurnLease){.peer = peer, .failure = error};
}

static void turnGrant(Turn *turn, TurnLease *lease, uint64_t now, uint32_t seconds) {
  if (lease->expires) ++turn->refreshes;
  uint64_t lifetime = seconds * TURN_SECOND;
  uint64_t interval = lifetime * 4 / 5;
  if (lease != &turn->allocation) turnEarlier(&interval, turn->config.refresh_ms * TURN_MS);
  lease->expires = turnAfter(now, lifetime);
  lease->refresh = turnAfter(now, interval);
}

static void turnSuccess(Turn *turn, TurnRequest *request, const StunMessage *msg, uint64_t now) {
  TurnLease *lease  = request->lease;
  uint16_t   method = request->method;
  turnRemove(turn, request);
  if (lease == &turn->allocation) {
    StunAttr lifetime = rtcStunFind(msg, TURN_LIFETIME);
    if (lifetime.size != 4 || !stunGet32(lifetime.data)) {
      turnFail(turn, xErrno_InvalidArg);
      return;
    }
    if (method == TURN_ALLOCATE) {
      xRtcAddress relayed, mapped;
      if (!rtcStunAddress(msg, TURN_XOR_RELAYED, &relayed) || !turnValidAddress(&relayed) ||
          relayed.family != turn->config.server.family ||
          !rtcStunAddress(msg, RTC_XOR_MAPPED, &mapped) || !turnValidAddress(&mapped)) {
        turnFail(turn, xErrno_InvalidArg);
        return;
      }
      turn->relayed = relayed;
      turn->mapped  = mapped;
    }
    turn->lifetime = stunGet32(lifetime.data);
    turnGrant(turn, lease, now, turn->lifetime);
    if (method == TURN_ALLOCATE) turnEmit(turn, xRtcTurnState_Allocated, xErrno_Ok);
    return;
  }
  if (method == TURN_BIND) {
    turnGrant(turn, lease, now, 600);
    // ChannelBind also grants the IP permission. Supersede a parallel
    // CreatePermission so its late response cannot undo the newer grant.
    lease = turnPermission(turn, &lease->peer);
    if (lease->pending) turnRemove(turn, lease->pending);
  }
  turnGrant(turn, lease, now, 300);
}

static void turnResponse(Turn *turn, const StunMessage *msg, uint64_t now) {
  TurnRequest *request = turn->requests;
  while (request) {
    if (request->sends &&
        (msg->type == (request->method | TURN_SUCCESS) ||
         msg->type == (request->method | TURN_ERROR)) &&
        !memcmp(request->data + 8, msg->data + 8, RTC_STUN_ID))
      break;
    request = request->next;
  }
  if (!request) return;
  bool success = msg->type == (request->method | TURN_SUCCESS);
  int  code    = success ? 0 : rtcStunError(msg);
  if (!success && (code < 300 || code > 699)) return;
  if (request->authenticated && !rtcStunVerify(msg, turn->key, sizeof(turn->key))) {
    if (turn->config.transport == xRtcTurnTransport_Stream)
      turnReject(turn, request, xErrno_InvalidState);
    return;
  }
  if (success) {
    turnSuccess(turn, request, msg, now);
    return;
  }
  if ((code == 401 && request->method == TURN_ALLOCATE && !request->authenticated) ||
      (code == 438 && request->authenticated && !request->retried)) {
    xErrno err = turnChallenge(turn, msg);
    if (err) {
      turnReject(turn, request, err);
      return;
    }
    if (request->lease != &turn->allocation) --turn->in_flight;
    // A challenge starts a fresh transaction. Keep the same resource slot.
    turn->deadline   = 0;
    request->retried = code == 438;
    request->size    = 0;
    request->sends   = 0;
    request->retry   = 0;
    request->id      = 0;
    return;
  }
  if (code == 437)
    turnFail(turn, xErrno_NotFound);
  else
    turnReject(turn, request, xErrno_SysError);
}

static void turnDeliver(Turn *turn, const xRtcAddress *peer, const uint8_t *data, size_t size,
                        uint64_t now) {
  if (turn->reads.count == turn->config.queue_capacity || !turnReady(turn, now, peer)) return;
  TurnPacket *packet = malloc(sizeof(*packet) + size);
  if (!packet) {
    turnFail(turn, xErrno_NoMemory);
    return;
  }
  packet->next = NULL;
  packet->peer = *peer;
  packet->size = size;
  if (size) memcpy(packet->data, data, size);
  turnPush(&turn->reads, packet);
}

static void turnFrame(Turn *turn, const uint8_t *data, size_t size, uint64_t now) {
  if (size < 4) return;
  uint16_t type = stunGet16(data);
  if (type >= 0x4000 && type <= 0x4fff) {
    size_t length = stunGet16(data + 2);
    // UDP padding is optional. Stream framing already included the padding.
    if (size != 4 + length && size != 4 + turnPadded(length)) return;
    for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i) {
      TurnLease *channel = &turn->channels[i];
      if (channel->number == type && channel->expires > now) {
        turnDeliver(turn, &channel->peer, data + 4, length, now);
        return;
      }
    }
    return;
  }
  StunMessage msg;
  if (!rtcStunParse(&msg, data, size)) return;
  if (type != TURN_DATA) {
    turnResponse(turn, &msg, now);
    return;
  }
  StunAttr    payload = rtcStunFind(&msg, TURN_PAYLOAD);
  xRtcAddress peer;
  if (payload.data && rtcStunAddress(&msg, TURN_XOR_PEER, &peer) && turnValidAddress(&peer))
    turnDeliver(turn, &peer, payload.data, payload.size, now);
}

static size_t turnFrameSize(const uint8_t *prefix) {
  size_t length = stunGet16(prefix + 2);
  if ((prefix[0] & 0xc0) == 0) return RTC_STUN_HEADER + length;
  if ((prefix[0] & 0xc0) == 0x40) return 4 + turnPadded(length);
  return 0;
}

// Only a split frame needs storage. Both wire formats give the length in
// their first four bytes, so a read batch can contain any number of frames.
static xErrno turnStream(Turn *turn, const uint8_t *data, size_t size, uint64_t now) {
  while (size && turn->state != xRtcTurnState_Failed) {
    if (!turn->used && size >= 4) {
      size_t frame = turnFrameSize(data);
      if (!frame) return xErrno_Ok;
      if (frame <= size) {
        turnFrame(turn, data, frame, now);
        data += frame;
        size -= frame;
        continue;
      }
    }
    size_t needed = turn->used < 4 ? 4 : turnFrameSize(turn->stream);
    if (!needed) {
      turn->used = 0;
      return xErrno_Ok;
    }
    if (needed > turn->capacity) {
      size_t   capacity = needed < 1024 ? 1024 : needed;
      uint8_t *buffer   = realloc(turn->stream, capacity);
      if (!buffer) return xErrno_NoMemory;
      turn->stream   = buffer;
      turn->capacity = capacity;
    }
    size_t take = needed - turn->used;
    if (take > size) take = size;
    memcpy(turn->stream + turn->used, data, take);
    turn->used += take;
    data += take;
    size -= take;
    if (turn->used < 4) continue;
    size_t frame = turnFrameSize(turn->stream);
    if (!frame) {
      turn->used = 0;
      return xErrno_Ok;
    }
    if (turn->used == frame) {
      turn->used = 0;
      turnFrame(turn, turn->stream, frame, now);
    }
  }
  return xErrno_Ok;
}

static void turnExpire(Turn *turn, uint64_t now) {
  if (turn->state == xRtcTurnState_Allocated && turn->allocation.expires <= now) {
    turnFail(turn, xErrno_Timeout);
    return;
  }
  for (TurnRequest *request = turn->requests, *next; request; request = next) {
    next = request->next;
    if (!request->sends) continue;
    if (request->timeout <= now) {
      turnReject(turn, request, xErrno_Timeout);
      if (turn->state == xRtcTurnState_Failed) return;
    } else if (request->retry <= now) {
      request->retry = 0;
    }
  }
  if (turn->state != xRtcTurnState_Allocated) return;
  for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    TurnLease *channel = &turn->channels[i];
    if (channel->expires && channel->expires <= now) turnEndLease(turn, channel);
  }
  for (size_t i = 0; i < XRTC_TURN_PERMISSIONS; ++i) {
    TurnLease *permission = &turn->permissions[i];
    if (permission->expires && permission->expires <= now) turnEndLease(turn, permission);
  }
}

// A bind renews both grants. If the bind fails, the independent permission
// can still be refreshed while the allocation remains valid.
static uint64_t turnRenewAt(const Turn *turn, const TurnLease *lease) {
  if (!lease->expires || lease->pending) return TURN_NEVER;
  if (lease != &turn->allocation && !lease->number && turnHasBind(turn, lease, true))
    return TURN_NEVER;
  return lease->refresh;
}

static void turnRenew(Turn *turn, uint64_t now) {
  if (turn->state != xRtcTurnState_Allocated) return;
  if (turnRenewAt(turn, &turn->allocation) <= now) {
    xErrno err = turnBegin(turn, &turn->allocation, TURN_REFRESH);
    if (err) {
      turnFail(turn, err);
      return;
    }
  }
  for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i) {
    TurnLease *channel = &turn->channels[i];
    if (turnRenewAt(turn, channel) <= now && turnBegin(turn, channel, TURN_BIND))
      turnEndLease(turn, channel);
  }
  for (size_t i = 0; i < XRTC_TURN_PERMISSIONS; ++i) {
    TurnLease *permission = &turn->permissions[i];
    if (turnRenewAt(turn, permission) <= now && turnBegin(turn, permission, TURN_PERMISSION))
      turnEndLease(turn, permission);
  }
}

static void turnLeaseDeadline(const Turn *turn, const TurnLease *lease, uint64_t *deadline) {
  if (!lease->expires) return;
  turnEarlier(deadline, lease->expires);
  turnEarlier(deadline, turnRenewAt(turn, lease));
}

static uint64_t turnDeadline(Turn *turn) {
  if (turn->deadline) return turn->deadline;
  uint64_t deadline = TURN_NEVER;
  for (TurnRequest *request = turn->requests; request; request = request->next) {
    if (!request->sends) continue;
    turnEarlier(&deadline, request->timeout);
    if (request->retry) turnEarlier(&deadline, request->retry);
  }
  if (turn->state == xRtcTurnState_Allocated) {
    turnLeaseDeadline(turn, &turn->allocation, &deadline);
    for (size_t i = 0; i < XRTC_TURN_PERMISSIONS; ++i)
      turnLeaseDeadline(turn, &turn->permissions[i], &deadline);
    for (size_t i = 0; i < XRTC_TURN_CHANNELS; ++i)
      turnLeaseDeadline(turn, &turn->channels[i], &deadline);
  }
  turn->deadline = deadline;
  return deadline;
}

static xErrno turnAdvance(Turn *turn, uint64_t now) {
  if (!turn || now == TURN_NEVER) return xErrno_InvalidArg;
  if (turn->active_id) return xErrno_InvalidState;
  if (turnDeadline(turn) <= now) {
    turn->deadline = 0;
    turnExpire(turn, now);
    turnRenew(turn, now);
  }
  return xErrno_Ok;
}

xErrno xRtcTurnPollTimeout(xRtcTurn handle, uint64_t *deadline_ns) {
  if (!handle || !deadline_ns) return xErrno_InvalidArg;
  uint64_t deadline = turnDeadline(handle);
  if (deadline == TURN_NEVER) return xErrno_Again;
  *deadline_ns = deadline;
  return xErrno_Ok;
}

xErrno xRtcTurnHandleTimeout(xRtcTurn handle, uint64_t now) {
  return turnAdvance(handle, now);
}

xErrno xRtcTurnCreate(const xRtcTurnConfig *config, const uint8_t seed[XRTC_TURN_SEED_SIZE],
                      xRtcTurn *out) {
  if (!config || !seed || !out || !turnValidAddress(&config->server) ||
      (config->transport != xRtcTurnTransport_UDP &&
       config->transport != xRtcTurnTransport_Stream) ||
      !config->username[0] || !memchr(config->username, 0, sizeof(config->username)) ||
      !config->password[0] || !memchr(config->password, 0, sizeof(config->password)) ||
      config->queue_capacity > 1024 || config->refresh_ms > 600000)
    return xErrno_InvalidArg;
  Turn *turn = calloc(1, sizeof(*turn));
  if (!turn) return xErrno_NoMemory;
  turn->config       = *config;
  turn->state        = xRtcTurnState_New;
  turn->next_channel = 0x4001;
  turn->tail         = &turn->requests;
  if (!turn->config.queue_capacity) turn->config.queue_capacity = XRTC_TURN_QUEUE_CAPACITY;
  if (!turn->config.refresh_ms) turn->config.refresh_ms = XRTC_TURN_REFRESH_MS;
  memcpy(turn->seed, seed, sizeof(turn->seed));
  *out = turn;
  return xErrno_Ok;
}

xErrno xRtcTurnStart(xRtcTurn handle, uint64_t now) {
  Turn *turn = handle;
  if (!turn || now == TURN_NEVER) return xErrno_InvalidArg;
  if (turn->state != xRtcTurnState_New) return xErrno_InvalidState;
  xErrno err = turnBegin(turn, &turn->allocation, TURN_ALLOCATE);
  if (!err) turn->state = xRtcTurnState_Allocating;
  return err;
}

xErrno xRtcTurnHandleRead(xRtcTurn handle, uint64_t now, const uint8_t *data, size_t size) {
  Turn *turn = handle;
  if (!data && size) return xErrno_InvalidArg;
  // Expire before matching responses, including when the timer callback is late.
  xErrno err = turnAdvance(turn, now);
  if (err) return err;
  if (turn->state != xRtcTurnState_Allocated && turn->state != xRtcTurnState_Allocating)
    return xErrno_Ok;
  if (turn->config.transport == xRtcTurnTransport_Stream) {
    err = turnStream(turn, data, size, now);
    if (err) {
      // Earlier frames from the same input may already have been consumed.
      turnFail(turn, err);
      return err;
    }
  } else {
    turnFrame(turn, data, size, now);
  }
  return turnAdvance(turn, now);
}

xErrno xRtcTurnPermissionReady(xRtcTurn handle, uint64_t now, const xRtcAddress *peer) {
  if (!handle || !turnValidAddress(peer)) return xErrno_InvalidArg;
  return turnReady(handle, now, peer) ? xErrno_Ok : xErrno_Again;
}

xErrno xRtcTurnPermissionState(xRtcTurn handle, uint64_t now, const xRtcAddress *peer, bool *ready,
                               uint64_t *expires_ns) {
  Turn *turn = handle;
  if (!turn || !turnValidAddress(peer) || !ready) return xErrno_InvalidArg;
  *ready = false;
  if (expires_ns) *expires_ns = 0;
  if (turn->state != xRtcTurnState_Allocated || turn->allocation.expires <= now)
    return xErrno_Again;
  TurnLease *permission = turnPermission(turn, peer);
  if (!permission) return xErrno_Again;
  *ready = permission->expires > now;
  if (!*ready && !permission->pending && !turnHasBind(turn, permission, true)) return xErrno_Again;
  if (*ready && expires_ns) *expires_ns = permission->expires;
  return xErrno_Ok;
}

xErrno xRtcTurnHandlePermission(xRtcTurn handle, uint64_t now, const xRtcAddress *peer) {
  Turn *turn = handle;
  if (!turnValidAddress(peer)) return xErrno_InvalidArg;
  xErrno err = turnAdvance(turn, now);
  if (err) return err;
  if (turn->state != xRtcTurnState_Allocated) return xErrno_Again;
  if (peer->family != turn->relayed.family) return xErrno_InvalidArg;
  TurnLease *permission = turnPermission(turn, peer);
  if (!permission) permission = turnReserve(turn->permissions, XRTC_TURN_PERMISSIONS, peer);
  if (!permission) return xErrno_NoMemory;
  if (permission->failure) {
    err         = permission->failure;
    *permission = (TurnLease){0};
    return err;
  }
  if (permission->expires) return xErrno_Ok;
  if (permission->pending || turnHasBind(turn, permission, true)) return xErrno_Again;
  err = turnBegin(turn, permission, TURN_PERMISSION);
  if (err) turnEndLease(turn, permission);
  return err ? err : xErrno_Again;
}

xErrno xRtcTurnHandleChannelBind(xRtcTurn handle, uint64_t now, const xRtcAddress *peer) {
  Turn *turn = handle;
  if (!turnValidAddress(peer)) return xErrno_InvalidArg;
  xErrno err = turnAdvance(turn, now);
  if (err) return err;
  if (turn->state != xRtcTurnState_Allocated) return xErrno_InvalidState;
  if (peer->family != turn->relayed.family) return xErrno_InvalidArg;
  TurnLease *channel = turnChannel(turn, peer);
  if (channel) return channel->expires ? xErrno_Ok : xErrno_Again;
  if (turn->next_channel > 0x4fff) return xErrno_NoMemory;
  channel = turnReserve(turn->channels, XRTC_TURN_CHANNELS, peer);
  if (!channel) return xErrno_NoMemory;
  // Reserve the IP slot before asking the server to grant both resources.
  TurnLease *permission = turnPermission(turn, peer);
  if (!permission) permission = turnReserve(turn->permissions, XRTC_TURN_PERMISSIONS, peer);
  if (!permission) {
    *channel = (TurnLease){0};
    return xErrno_NoMemory;
  }
  permission->failure = xErrno_Ok;
  channel->number     = turn->next_channel++;
  err                 = turnBegin(turn, channel, TURN_BIND);
  if (err) turnEndLease(turn, channel);
  return err ? err : xErrno_Again;
}

xErrno xRtcTurnWriteReady(xRtcTurn handle, uint64_t now, const xRtcAddress *peer) {
  Turn *turn = handle;
  if (!turn || !turnValidAddress(peer)) return xErrno_InvalidArg;
  if (turn->writes.count >= turn->config.queue_capacity || !turnReady(turn, now, peer))
    return xErrno_Again;
  return xErrno_Ok;
}

static xErrno turnEncodeIndication(Turn *turn, TurnPacket *packet, const uint8_t *data,
                                   size_t size) {
  uint8_t id[RTC_STUN_ID];
  xErrno  err = turnTransactionId(turn, id);
  if (err) return err;
  StunWriter writer;
  rtcStunBegin(&writer, packet->data, packet->size, TURN_SEND, id);
  rtcStunAddAddress(&writer, TURN_XOR_PEER, &packet->peer);
  rtcStunAdd(&writer, TURN_PAYLOAD, data, size);
  err = rtcStunFinish(&writer, NULL, 0);
  if (!err) packet->size = writer.size;
  return err;
}

static size_t turnEnvelope(const xRtcAddress *peer) {
  return RTC_STUN_HEADER + (peer->family == 4 ? 12 : 24) + 4 + 8;
}

static size_t turnLimit(const Turn *turn) {
  if (turn->config.transport == xRtcTurnTransport_Stream) return XRTC_TURN_PACKET_MAX;
  return turn->config.server.family == 4 ? 65507 : 65527;
}

uint32_t xRtcTurnRefreshes(xRtcTurn handle) {
  const Turn *turn = handle;
  return turn ? turn->refreshes : 0;
}

size_t xRtcTurnMaxPayload(xRtcTurn handle, const xRtcAddress *peer) {
  if (!handle || !peer) return 0;
  return (turnLimit(handle) - turnEnvelope(peer)) & ~(size_t)3;
}

xErrno xRtcTurnHandleWrite(xRtcTurn handle, uint64_t now, const xRtcAddress *peer,
                           const uint8_t *data, size_t size) {
  Turn *turn = handle;
  if (!turnValidAddress(peer) || (!data && size) || size > UINT16_MAX) return xErrno_InvalidArg;
  xErrno err = turnAdvance(turn, now);
  if (err) return err;
  if (turn->state != xRtcTurnState_Allocated) return xErrno_InvalidState;
  err = xRtcTurnWriteReady(turn, now, peer);
  if (err) return err;

  bool       stream  = turn->config.transport == xRtcTurnTransport_Stream;
  TurnLease *channel = turnChannel(turn, peer);
  uint16_t   number  = channel && channel->expires ? channel->number : 0;
  size_t     length;
  if (number) {
    length = 4 + (stream ? turnPadded(size) : size);
  } else {
    // XOR-PEER-ADDRESS, DATA header and FINGERPRINT.
    length = turnEnvelope(peer) + turnPadded(size);
  }
  if (length > turnLimit(turn)) return xErrno_InvalidArg;
  TurnPacket *packet = malloc(sizeof(*packet) + length);
  if (!packet) return xErrno_NoMemory;
  *packet = (TurnPacket){.peer = *peer, .channel = number, .size = length};
  if (number) {
    stunPut16(packet->data, number);
    stunPut16(packet->data + 2, (uint16_t)size);
    if (size) memcpy(packet->data + 4, data, size);
    memset(packet->data + 4 + size, 0, length - 4 - size);
  } else {
    err = turnEncodeIndication(turn, packet, data, size);
    if (err) {
      free(packet);
      return err;
    }
  }
  turnPush(&turn->writes, packet);
  return xErrno_Ok;
}

// Peer requests wait in creation order when all transaction slots are busy.
// Allocation maintenance is independent of both peer and application budgets.
static TurnRequest *turnNextRequest(Turn *turn) {
  TurnRequest *allocation = turn->allocation.pending;
  if (allocation && !allocation->retry) return allocation;
  for (TurnRequest *request = turn->requests; request; request = request->next) {
    if (request->retry) continue;
    if (request->sends || turn->in_flight < turn->config.queue_capacity) return request;
  }
  return NULL;
}

xErrno xRtcTurnPollWrite(xRtcTurn handle, uint64_t now, xRtcTurnWrite *out) {
  Turn *turn = handle;
  if (!out) return xErrno_InvalidArg;
  xErrno err = turnAdvance(turn, now);
  if (err) return err;
  if (turn->blocked) return xErrno_Again;
  TurnRequest *request = turnNextRequest(turn);
  if (request) {
    // Encode once on admission, using the latest nonce. Retransmissions and
    // writable retries reuse these bytes and the original STUN transaction ID.
    if (!request->size) {
      err = turnEncodeRequest(turn, request, false);
      if (err) {
        turnReject(turn, request, err);
        return err;
      }
    }
    if (!request->id) request->id = ++turn->write_id;
    out->id   = request->id;
    out->data = request->data;
    out->size = request->size;
  } else {
    TurnPacket *packet = turn->writes.first;
    if (!packet) return xErrno_Again;
    if (!packet->id) packet->id = ++turn->write_id;
    out->id   = packet->id;
    out->data = packet->data;
    out->size = packet->size;
  }
  out->destination     = turn->config.server;
  turn->active_id      = out->id;
  turn->active_request = request;
  return xErrno_Ok;
}

static void turnAccept(Turn *turn, TurnRequest *request, uint64_t now) {
  turn->deadline = 0;
  if (!request->sends) {
    if (request->lease != &turn->allocation) ++turn->in_flight;
    request->timeout = turnAfter(now, XRTC_TURN_TRANSACTION_TIMEOUT_MS * TURN_MS);
  }
  request->id = 0;
  ++request->sends;
  request->retry = TURN_NEVER;
  if (turn->config.transport == xRtcTurnTransport_UDP && request->sends < 7) {
    uint64_t retry = turnAfter(now, (500 * TURN_MS) << (request->sends - 1));
    if (retry < request->timeout) request->retry = retry;
  }
}

xErrno xRtcTurnHandleWriteResult(xRtcTurn handle, uint64_t now, uint64_t id, xErrno result) {
  Turn *turn = handle;
  if (!turn || !id || turn->active_id != id || now == TURN_NEVER) return xErrno_InvalidArg;
  TurnRequest *request = turn->active_request;
  turn->active_request = NULL;
  turn->active_id      = 0;
  if (result == xErrno_Again) {
    turn->blocked = true;
  } else if (!request) {
    free(turnPop(&turn->writes));
  } else if (turn->state == xRtcTurnState_Closed) {
    turnRemove(turn, request);
  } else if (result) {
    turnReject(turn, request, result);
  } else {
    turnAccept(turn, request, now);
  }
  return turnAdvance(turn, now);
}

xErrno xRtcTurnHandleWritable(xRtcTurn handle, uint64_t now) {
  Turn  *turn = handle;
  xErrno err  = turnAdvance(turn, now);
  if (err) return err;
  turn->blocked = false;
  return xErrno_Ok;
}

xErrno xRtcTurnPollRead(xRtcTurn handle, xRtcTurnRead *out) {
  Turn *turn = handle;
  if (!turn || !out) return xErrno_InvalidArg;
  free(turn->borrowed);
  turn->borrowed = NULL;
  if (!turn->reads.first) return xErrno_Again;
  TurnPacket *packet = turnPop(&turn->reads);
  turn->borrowed     = packet;
  *out = (xRtcTurnRead){.peer = packet->peer, .data = packet->data, .size = packet->size};
  return xErrno_Ok;
}

xErrno xRtcTurnPollEvent(xRtcTurn handle, xRtcTurnEvent *out) {
  Turn *turn = handle;
  if (!turn || !out) return xErrno_InvalidArg;
  if (turn->polled == turn->emitted) return xErrno_Again;
  *out = turn->events[turn->polled++];
  return xErrno_Ok;
}

xErrno xRtcTurnGetState(xRtcTurn handle, xRtcTurnState *state, xRtcAddress *relayed,
                        uint32_t *lifetime) {
  Turn *turn = handle;
  if (!turn) return xErrno_InvalidArg;
  if (state) *state = turn->state;
  if (relayed) *relayed = turn->relayed;
  if (lifetime) *lifetime = turn->lifetime;
  return turn->error;
}

bool xRtcTurnNeedsRelease(xRtcTurn handle, uint64_t now) {
  const Turn *turn = handle;
  if (!turn) return false;
  if (turn->state == xRtcTurnState_Allocated) return turn->allocation.expires > now;
  // The server can create a lease before the Allocate success reaches us.
  // A challenge starts a new transaction with zero accepted submissions.
  const TurnRequest *pending = turn->allocation.pending;
  return turn->state == xRtcTurnState_Allocating && pending && pending->sends;
}

xErrno xRtcTurnClose(xRtcTurn handle, uint64_t now) {
  Turn *turn = handle;
  if (!turn || now == TURN_NEVER) return xErrno_InvalidArg;
  if (turn->state == xRtcTurnState_Closed) return xErrno_Ok;
  if (turn->active_id) return xErrno_InvalidState;
  // Prepare the one-shot release before cancelling anything. Even a full
  // queue can close, and an encoding failure leaves the allocation intact.
  TurnRequest *release = NULL;
  if (xRtcTurnNeedsRelease(turn, now)) {
    release = calloc(1, sizeof(*release));
    if (!release) return xErrno_NoMemory;
    release->method = TURN_REFRESH;
    release->lease  = &turn->allocation;
    xErrno err      = turnEncodeRequest(turn, release, true);
    if (err) {
      free(release);
      return err;
    }
  }
  turnClear(turn);
  if (release) turnEnqueue(turn, release);
  turnEmit(turn, xRtcTurnState_Closed, xErrno_Ok);
  return xErrno_Ok;
}

void xRtcTurnDestroy(xRtcTurn handle) {
  Turn *turn = handle;
  if (!turn) return;
  turnClear(turn);
  free(turn->stream);
  free(turn);
}
