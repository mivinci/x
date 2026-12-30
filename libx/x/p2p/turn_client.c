/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * turn_client.c - TURN client (RFC 5766)
 */

#include "turn_client.h"

#include "ice_private.h"
#include "stun_attr.h"
#include "stun_msg.h"

#include <string.h>

#include <x/base/log.h>
#include <x/base/random.h>
#include <x/crypto/md5.h>

/* Renew at 80% of the fixed 300 second permission lifetime (RFC 5766 §8). */
#define XTURN_PERMISSION_REFRESH_MS (300u * XTURN_REFRESH_RATIO * 10u)

/* ───────────────────── Helpers ───────────────────── */

static size_t sockaddr_size(const struct sockaddr *addr) {
  if (addr->sa_family == AF_INET) return sizeof(struct sockaddr_in);
  if (addr->sa_family == AF_INET6) return sizeof(struct sockaddr_in6);
  return 0;
}

static bool sockaddr_ip_equal(const struct sockaddr *a, const struct sockaddr *b) {
  if (a->sa_family != b->sa_family) return false;
  if (a->sa_family == AF_INET) {
    return ((const struct sockaddr_in *)a)->sin_addr.s_addr ==
           ((const struct sockaddr_in *)b)->sin_addr.s_addr;
  }
  return memcmp(&((const struct sockaddr_in6 *)a)->sin6_addr,
                &((const struct sockaddr_in6 *)b)->sin6_addr, sizeof(struct in6_addr)) == 0;
}

static int parse_error_code(const xStunMsg *msg) {
  int           code = 0;
  xStunAttrIter iter;
  xStunAttr     attr;
  xStunAttrIterInit(&iter, msg);
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_ErrorCode) xStunAttrDecodeErrorCode(&attr, &code, NULL, NULL);
  }
  return code;
}

/* Store the realm and nonce of a 401 or 438 response. A truncated value could
 * never authenticate, so reject the challenge and keep the previous one. */
static bool update_challenge(xTurnClient *tc, const xStunMsg *msg) {
  xStunAttr     realm = {0}, nonce = {0}, attr;
  xStunAttrIter iter;
  xStunAttrIterInit(&iter, msg);
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_Realm) realm = attr;
    if (attr.type == xStunAttrType_Nonce) nonce = attr;
  }
  if (!realm.length || realm.length >= sizeof(tc->realm) || !nonce.length ||
      nonce.length >= sizeof(tc->nonce))
    return false;
  memcpy(tc->realm, realm.value, realm.length);
  tc->realm[realm.length] = '\0';
  memcpy(tc->nonce, nonce.value, nonce.length);
  tc->nonce[nonce.length] = '\0';
  return true;
}

/* ───────────────────── Requests ───────────────────── */

typedef struct {
  uint8_t         buf[XSTUN_MAX_MSG_SIZE];
  uint8_t         txn_id[XSTUN_TXN_ID_SIZE];
  xStunAttrWriter attrs;
} TurnRequest;

static xErrno request_init(TurnRequest *req, xStunMsgType type) {
  xErrno err = xRandomBytes(req->txn_id, sizeof(req->txn_id));
  if (err != xErrno_Ok) return err;
  xStunMsg msg;
  xStunMsgInit(&msg, type, req->txn_id);
  if (xStunMsgEncode(&msg, req->buf, sizeof(req->buf)) < 0) return xErrno_NoMemory;
  xStunAttrWriterInit(&req->attrs, req->buf + XSTUN_HEADER_SIZE,
                      sizeof(req->buf) - XSTUN_HEADER_SIZE);
  return xErrno_Ok;
}

/* Sign with key = MD5(username ":" realm ":" password), RFC 5389 §15.4. */
static xErrno authenticate(const xTurnClient *tc, TurnRequest *req) {
  const char *parts[] = {tc->config.username, ":", tc->realm, ":", tc->config.password};
  uint8_t     key[XCRYPTO_MD5_DIGEST_SIZE];
  xMd5Ctx     md5;
  xErrno      err = xMd5Init(&md5);
  for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]) && err == xErrno_Ok; ++i)
    err = xMd5Update(&md5, (const uint8_t *)parts[i], strlen(parts[i]));
  if (err == xErrno_Ok) err = xMd5Final(&md5, key);
  if (err == xErrno_Ok) err = xStunAttrWriteUsername(&req->attrs, tc->config.username, NULL);
  if (err == xErrno_Ok) err = xStunAttrWriteRealm(&req->attrs, tc->realm);
  if (err == xErrno_Ok) err = xStunAttrWriteNonce(&req->attrs, tc->nonce);
  if (err == xErrno_Ok)
    err = xStunAttrWriteMessageIntegrity(&req->attrs, req->buf, key, sizeof(key));
  return err;
}

static xErrno request_send(xTurnClient *tc, TurnRequest *req, xStunTxnFunc done, void *arg) {
  if (tc->has_credentials) {
    xErrno err = authenticate(tc, req);
    if (err != xErrno_Ok) return err;
  }
  xWriteU16BE(req->buf + 2, (uint16_t)req->attrs.pos);
  return xStunTxnMgrSendRaw(&tc->txn_mgr, req->buf, XSTUN_HEADER_SIZE + req->attrs.pos,
                            (const struct sockaddr *)&tc->config.server, tc->config.send_fn,
                            tc->config.send_arg, done, arg);
}

/* ───────────────────── Init / Destroy ───────────────────── */

void xTurnClientInit(xTurnClient *tc, const xTurnConfig *config) {
  memset(tc, 0, sizeof(*tc));
  tc->config                = *config;
  tc->loop                  = xEventLoopCurrent();
  tc->state                 = xTurnState_Idle;
  tc->next_channel          = XTURN_CHANNEL_MIN;
  tc->permission_refresh_ms = XTURN_PERMISSION_REFRESH_MS;
  xStunTxnMgrInit(&tc->txn_mgr);
}

/* Leave the active state first. Cancelling a transaction runs its callback,
 * which must not send again or start a timer. */
static void deactivate(xTurnClient *tc, xTurnState state) {
  tc->state = state;
  if (tc->refresh_timer) xTimerStop(tc->refresh_timer);
  tc->refresh_timer = NULL;
  for (int i = 0; i < tc->permission_count; i++) {
    xTurnPermission *perm = &tc->permissions[i];
    if (perm->timer) xTimerStop(perm->timer);
    perm->timer = NULL;
  }
  xStunTxnMgrCancelAll(&tc->txn_mgr);
}

void xTurnClientDestroy(xTurnClient *tc) {
  if (tc) deactivate(tc, xTurnState_Idle);
}

static void fail(xTurnClient *tc, xErrno err) {
  deactivate(tc, xTurnState_Failed);
  if (tc->config.on_failed) tc->config.on_failed(err, tc->config.ctx);
}

/* ───────────────────── Refresh ───────────────────── */

static void schedule_refresh(xTurnClient *tc);

static void on_refresh_response(const xStunMsg *msg, const struct sockaddr *from, void *arg);

static xErrno send_refresh(xTurnClient *tc) {
  TurnRequest req;
  xErrno      err = request_init(&req, xStunMsgType_RefreshRequest);
  if (err == xErrno_Ok) err = xStunAttrWriteLifetime(&req.attrs, tc->lifetime);
  if (err == xErrno_Ok) err = request_send(tc, &req, on_refresh_response, tc);
  return err;
}

static void refresh_timer_cb(void *arg) {
  xTurnClient *tc     = arg;
  tc->refresh_timer   = NULL;
  tc->refresh_retried = false;
  /* A local send can fail while the network changes. Use the time left. */
  if (send_refresh(tc) != xErrno_Ok)
    tc->refresh_timer = xTimerStart(refresh_timer_cb, tc, NULL, 1000, 0);
}

static void on_refresh_response(const xStunMsg        *msg,
                                const struct sockaddr *from __attribute__((unused)), void *arg) {
  xTurnClient *tc = arg;
  if (tc->state != xTurnState_Allocated) return;
  if (!msg) {
    fail(tc, xErrno_Timeout);
    return;
  }
  if (xStunMsgIsErrorResponse(msg->type)) {
    if (parse_error_code(msg) == 438 && update_challenge(tc, msg) && !tc->refresh_retried) {
      tc->refresh_retried = true;
      if (send_refresh(tc) == xErrno_Ok) return;
    }
    fail(tc, xErrno_SysError);
    return;
  }

  /* Update lifetime from response */
  xStunAttrIter iter;
  xStunAttrIterInit(&iter, msg);
  xStunAttr attr;
  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_Lifetime && attr.length >= 4) {
      tc->lifetime = xReadU32BE(attr.value);
    }
  }
  schedule_refresh(tc);
}

static void schedule_refresh(xTurnClient *tc) {
  if (tc->lifetime == 0) return;
  uint64_t refresh_ms = (uint64_t)tc->lifetime * XTURN_REFRESH_RATIO * 10;
  tc->refresh_timer   = xTimerStart(refresh_timer_cb, tc, NULL, refresh_ms, 0);
}

/* ───────────────────── Allocate ───────────────────── */

static void on_allocate_response(const xStunMsg *msg, const struct sockaddr *from, void *arg);

static xErrno send_allocate(xTurnClient *tc) {
  TurnRequest req;
  xErrno      err = request_init(&req, xStunMsgType_AllocateRequest);
  if (err == xErrno_Ok) err = xStunAttrWriteRequestedTransport(&req.attrs, XTURN_TRANSPORT_UDP);
  if (err == xErrno_Ok) err = request_send(tc, &req, on_allocate_response, tc);
  return err;
}

static void on_allocate_response(const xStunMsg        *msg,
                                 const struct sockaddr *from __attribute__((unused)), void *arg) {
  xTurnClient *tc = arg;
  if (tc->state != xTurnState_Allocating) return;
  if (!msg) {
    fail(tc, xErrno_Timeout);
    return;
  }
  if (xStunMsgIsErrorResponse(msg->type)) {
    /* The first request carries no credentials and expects a challenge. */
    if (parse_error_code(msg) == 401 && !tc->has_credentials && update_challenge(tc, msg)) {
      tc->has_credentials = true;
      if (send_allocate(tc) == xErrno_Ok) return;
    }
    fail(tc, xErrno_SysError);
    return;
  }

  /* Success response — extract RELAYED-ADDRESS and LIFETIME */
  xStunAttrIter iter;
  xStunAttrIterInit(&iter, msg);
  xStunAttr attr;

  bool got_relayed = false;
  bool got_mapped  = false;

  while (xStunAttrIterNext(&iter, &attr)) {
    if (attr.type == xStunAttrType_XorRelayedAddress) {
      got_relayed =
        xStunAttrDecodeXorMappedAddress(&attr, msg->txn_id, &tc->relayed_addr) == xErrno_Ok;
    } else if (attr.type == xStunAttrType_XorMappedAddress) {
      got_mapped =
        xStunAttrDecodeXorMappedAddress(&attr, msg->txn_id, &tc->mapped_addr) == xErrno_Ok;
    } else if (attr.type == xStunAttrType_Lifetime && attr.length >= 4) {
      tc->lifetime = xReadU32BE(attr.value);
    }
  }

  if (!got_relayed) {
    fail(tc, xErrno_InvalidArg);
    return;
  }

  tc->state = xTurnState_Allocated;
  schedule_refresh(tc);

  if (tc->config.on_allocated) {
    tc->config.on_allocated((struct sockaddr *)&tc->relayed_addr,
                            got_mapped ? (struct sockaddr *)&tc->mapped_addr : NULL, tc->lifetime,
                            tc->config.ctx);
  }
}

xErrno xTurnClientAllocate(xTurnClient *tc) {
  if (tc->state != xTurnState_Idle) return xErrno_InvalidArg;
  tc->state  = xTurnState_Allocating;
  xErrno err = send_allocate(tc);
  if (err != xErrno_Ok) tc->state = xTurnState_Failed;
  return err;
}

/* ───────────────────── CreatePermission ───────────────────── */

static void on_permission_response(const xStunMsg *msg, const struct sockaddr *from, void *arg);

static xErrno send_permission(xTurnPermission *perm) {
  TurnRequest req;
  xErrno      err = request_init(&req, xStunMsgType_CreatePermissionRequest);
  if (err == xErrno_Ok)
    err =
      xStunAttrWriteXorPeerAddress(&req.attrs, (const struct sockaddr *)&perm->peer, req.txn_id);
  if (err == xErrno_Ok) err = request_send(perm->client, &req, on_permission_response, perm);
  perm->pending = err == xErrno_Ok;
  return err;
}

static void on_permission_response(const xStunMsg        *msg,
                                   const struct sockaddr *from __attribute__((unused)), void *arg) {
  xTurnPermission *perm = arg;
  xTurnClient     *tc   = perm->client;
  perm->pending         = false;
  if (tc->state != xTurnState_Allocated) return;
  if (msg && !xStunMsgIsErrorResponse(msg->type)) return;

  /* Retry a stale nonce once. The timer covers every other failure, so a
   * server that keeps rejecting us sees one renewal per interval. */
  int code = msg ? parse_error_code(msg) : 0;
  if (code == 438 && update_challenge(tc, msg) && !perm->retried) {
    perm->retried = true;
    if (send_permission(perm) == xErrno_Ok) return;
  }
  XDEBUG("[turn] CreatePermission failed, error=%d", code);
}

static void permission_timer_cb(void *arg) {
  xTurnPermission *perm = arg;
  if (perm->pending) return;
  perm->retried = false;
  if (send_permission(perm) != xErrno_Ok) XDEBUG("[turn] cannot renew a permission");
}

xErrno xTurnClientCreatePermission(xTurnClient *tc, const struct sockaddr *peer) {
  if (tc->state != xTurnState_Allocated) return xErrno_InvalidArg;
  size_t len = peer ? sockaddr_size(peer) : 0;
  if (len == 0) return xErrno_InvalidArg;
  for (int i = 0; i < tc->permission_count; i++) {
    if (sockaddr_ip_equal((const struct sockaddr *)&tc->permissions[i].peer, peer))
      return xErrno_Ok;
  }
  if (tc->permission_count >= XTURN_MAX_PERMISSIONS) return xErrno_NoMemory;

  xTurnPermission *perm = &tc->permissions[tc->permission_count];
  memset(perm, 0, sizeof(*perm));
  perm->client = tc;
  memcpy(&perm->peer, peer, len);
  const uint32_t interval = tc->permission_refresh_ms;
  perm->timer             = xTimerStart(permission_timer_cb, perm, NULL, interval, interval);
  if (!perm->timer) return xErrno_NoMemory;
  xErrno err = send_permission(perm);
  if (err != xErrno_Ok) {
    xTimerStop(perm->timer);
    perm->timer = NULL;
    return err;
  }
  tc->permission_count++;
  return xErrno_Ok;
}

/* ───────────────────── ChannelBind ───────────────────── */

static void on_channel_bind_response(const xStunMsg        *msg,
                                     const struct sockaddr *from __attribute__((unused)),
                                     void                  *arg __attribute__((unused))) {
  if (!msg || xStunMsgIsErrorResponse(msg->type))
    XDEBUG("[turn] ChannelBind failed, error=%d", msg ? parse_error_code(msg) : 0);
}

int xTurnClientChannelBind(xTurnClient *tc, const struct sockaddr *peer) {
  if (tc->state != xTurnState_Allocated) return -1;
  if (tc->channel_count >= XTURN_MAX_CHANNELS) return -1;
  if (tc->next_channel > XTURN_CHANNEL_MAX) return -1;
  size_t len = peer ? sockaddr_size(peer) : 0;
  if (len == 0) return -1;

  const uint16_t number = tc->next_channel;
  TurnRequest    req;
  xErrno         err = request_init(&req, xStunMsgType_ChannelBindRequest);
  if (err == xErrno_Ok) err = xStunAttrWriteChannelNumber(&req.attrs, number);
  if (err == xErrno_Ok) err = xStunAttrWriteXorPeerAddress(&req.attrs, peer, req.txn_id);
  if (err == xErrno_Ok) err = request_send(tc, &req, on_channel_bind_response, tc);
  if (err != xErrno_Ok) return -1;

  tc->next_channel++;
  xTurnChannel *binding = &tc->channels[tc->channel_count++];
  binding->number       = number;
  memcpy(&binding->peer, peer, len);
  binding->bound = true;
  return (int)number;
}

/* ───────────────────── Send Data ───────────────────── */

static int find_channel_for_peer(xTurnClient *tc, const struct sockaddr *peer) {
  for (int i = 0; i < tc->channel_count; i++) {
    if (!tc->channels[i].bound) continue;
    /* Compare addresses */
    const struct sockaddr *ch_peer = (const struct sockaddr *)&tc->channels[i].peer;
    if (ch_peer->sa_family != peer->sa_family) continue;

    if (peer->sa_family == AF_INET) {
      const struct sockaddr_in *a = (const struct sockaddr_in *)peer;
      const struct sockaddr_in *b = (const struct sockaddr_in *)ch_peer;
      if (a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr) {
        return (int)tc->channels[i].number;
      }
    } else if (peer->sa_family == AF_INET6) {
      const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)peer;
      const struct sockaddr_in6 *b = (const struct sockaddr_in6 *)ch_peer;
      if (a->sin6_port == b->sin6_port && memcmp(&a->sin6_addr, &b->sin6_addr, 16) == 0) {
        return (int)tc->channels[i].number;
      }
    }
  }
  return -1;
}

xErrno xTurnClientSendData(xTurnClient *tc, const struct sockaddr *peer, const uint8_t *data,
                           size_t len) {
  if (tc->state != xTurnState_Allocated) return xErrno_InvalidArg;
  if (len > XSTUN_MAX_MSG_SIZE) return xErrno_NoMemory;

  int ch = find_channel_for_peer(tc, peer);
  if (ch >= 0) {
    /* Use ChannelData — more efficient */
    uint8_t buf[XSTUN_MAX_MSG_SIZE];
    int     encoded = xTurnChannelDataEncode((uint16_t)ch, data, (uint16_t)len, buf, sizeof(buf));
    if (encoded < 0) return xErrno_NoMemory;
    return tc->config.send_fn(buf, (size_t)encoded, (struct sockaddr *)&tc->config.server,
                              tc->config.send_arg);
  }

  /* Fallback: Send Indication */
  TurnRequest req;
  xErrno      err = request_init(&req, xStunMsgType_SendIndication);
  if (err == xErrno_Ok) err = xStunAttrWriteXorPeerAddress(&req.attrs, peer, req.txn_id);
  if (err == xErrno_Ok) err = xStunAttrWriteData(&req.attrs, data, len);
  if (err != xErrno_Ok) return err;

  xWriteU16BE(req.buf + 2, (uint16_t)req.attrs.pos);
  size_t total = XSTUN_HEADER_SIZE + req.attrs.pos;

  return tc->config.send_fn(req.buf, total, (struct sockaddr *)&tc->config.server,
                            tc->config.send_arg);
}

/* ───────────────────── Message Handling ───────────────────── */

bool xTurnClientOnMessage(xTurnClient *tc, const xStunMsg *msg, const uint8_t *raw_buf,
                          size_t raw_len, const struct sockaddr *from) {
  /* First try to match to a pending transaction */
  if (xStunMsgIsSuccessResponse(msg->type) || xStunMsgIsErrorResponse(msg->type)) {
    return xStunTxnMgrOnResponse(&tc->txn_mgr, msg, raw_buf, raw_len, from);
  }

  /* Handle Data Indication */
  if (msg->type == xStunMsgType_DataIndication) {
    xStunAttrIter iter;
    xStunAttrIterInit(&iter, msg);
    xStunAttr attr;

    struct sockaddr_storage peer_addr;
    const uint8_t          *ind_data     = NULL;
    uint16_t                ind_data_len = 0;
    bool                    got_peer     = false;

    while (xStunAttrIterNext(&iter, &attr)) {
      if (attr.type == xStunAttrType_XorPeerAddress) {
        got_peer = xStunAttrDecodeXorMappedAddress(&attr, msg->txn_id, &peer_addr) == xErrno_Ok;
      } else if (attr.type == xStunAttrType_Data) {
        ind_data     = attr.value;
        ind_data_len = attr.length;
      }
    }

    if (got_peer && ind_data && tc->config.on_data) {
      tc->config.on_data(ind_data, ind_data_len, (struct sockaddr *)&peer_addr, tc->config.ctx);
    }
    return true;
  }

  return false;
}

bool xTurnClientOnChannelData(xTurnClient *tc, const uint8_t *buf, size_t len) {
  uint16_t       channel;
  const uint8_t *data;
  uint16_t       data_len;

  if (xTurnChannelDataDecode(buf, len, &channel, &data, &data_len) != xErrno_Ok) {
    return false;
  }

  /* Find the peer for this channel */
  for (int i = 0; i < tc->channel_count; i++) {
    if (tc->channels[i].number == channel && tc->channels[i].bound) {
      if (tc->config.on_data) {
        tc->config.on_data(data, data_len, (struct sockaddr *)&tc->channels[i].peer,
                           tc->config.ctx);
      }
      return true;
    }
  }

  return false;
}
