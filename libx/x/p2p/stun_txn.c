/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * stun_txn.c - STUN transaction management (RFC 5389 §7.2.1)
 */

#include "stun_txn.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/random.h>

/* ───────────────────── Helpers ───────────────────── */

static size_t sockaddr_len(const struct sockaddr *addr) {
  if (addr->sa_family == AF_INET) return sizeof(struct sockaddr_in);
  if (addr->sa_family == AF_INET6) return sizeof(struct sockaddr_in6);
  return 0;
}

/* Remove the transaction before calling out. A timeout, a response and
 * cancellation all compete for the same callback context. */
static void txn_finish(xStunTxnMgr *mgr, int index, const xStunMsg *msg,
                       const struct sockaddr *from) {
  xStunTxn *txn = mgr->txns[index];
  if (txn->timer) xTimerStop(txn->timer);
  mgr->count--;
  mgr->txns[index]      = mgr->txns[mgr->count];
  mgr->txns[mgr->count] = NULL;
  xStunTxnFunc cb       = txn->on_complete;
  void        *ctx      = txn->ctx;
  free(txn);
  if (cb) cb(msg, from, ctx);
}

/* ───────────────────── Timer Callback ───────────────────── */

static void txn_retransmit(void *arg);

static void txn_schedule_retransmit(xStunTxn *txn) {
  txn->timer = xTimerStart(txn_retransmit, txn, NULL, txn->rto_ms, 0);
}

static void txn_retransmit(void *arg) {
  xStunTxn *txn = (xStunTxn *)arg;
  txn->timer    = NULL;

  if (txn->retransmit_count < XSTUN_MAX_RETRANSMITS) {
    txn->retransmit_count++;
    txn->rto_ms *= 2;
    txn_schedule_retransmit(txn);
    if (txn->timer) {
      txn->send_fn(txn->msg_buf, txn->msg_len, (const struct sockaddr *)&txn->dest, txn->send_arg);
      return;
    }
  }

  xStunTxnMgr *mgr = txn->manager;
  for (int i = 0; i < mgr->count; ++i) {
    if (mgr->txns[i] == txn) {
      txn_finish(mgr, i, NULL, NULL);
      return;
    }
  }
}

/* ───────────────────── Manager ───────────────────── */

void xStunTxnMgrInit(xStunTxnMgr *mgr) {
  memset(mgr, 0, sizeof(*mgr));
  mgr->loop = xEventLoopCurrent();
}

void xStunTxnMgrDestroy(xStunTxnMgr *mgr) {
  xStunTxnMgrCancelAll(mgr);
}

void xStunTxnMgrCancelAll(xStunTxnMgr *mgr) {
  while (mgr->count > 0) {
    txn_finish(mgr, 0, NULL, NULL);
  }
}

static int txn_find(xStunTxnMgr *mgr, const uint8_t txn_id[XSTUN_TXN_ID_SIZE]) {
  for (int i = 0; i < mgr->count; i++) {
    if (memcmp(mgr->txns[i]->txn_id, txn_id, XSTUN_TXN_ID_SIZE) == 0) {
      return i;
    }
  }
  return -1;
}

/* ───────────────────── Send ───────────────────── */

xErrno xStunTxnMgrSend(xStunTxnMgr *mgr, xStunMsgType msg_type, const uint8_t *attrs,
                       uint16_t attrs_len, const struct sockaddr *dest, xStunTxnSendFunc send_fn,
                       void *send_arg, xStunTxnFunc on_complete, void *cb_arg) {
  if (!mgr || !dest || !send_fn || (attrs_len && !attrs)) return xErrno_InvalidArg;
  uint8_t id[XSTUN_TXN_ID_SIZE];
  if (xRandomBytes(id, sizeof(id)) != xErrno_Ok) return xErrno_SysError;

  xStunMsg msg;
  xStunMsgInit(&msg, msg_type, id);
  msg.attrs     = attrs;
  msg.attrs_len = attrs_len;
  uint8_t buf[XSTUN_MAX_MSG_SIZE];
  int     encoded = xStunMsgEncode(&msg, buf, sizeof(buf));
  if (encoded < 0) return xErrno_NoMemory;
  return xStunTxnMgrSendRaw(mgr, buf, (size_t)encoded, dest, send_fn, send_arg, on_complete,
                            cb_arg);
}

xErrno xStunTxnMgrSendRaw(xStunTxnMgr *mgr, const uint8_t *msg_buf, size_t msg_len,
                          const struct sockaddr *dest, xStunTxnSendFunc send_fn, void *send_arg,
                          xStunTxnFunc on_complete, void *cb_arg) {
  if (!mgr || !msg_buf || !dest || !send_fn) return xErrno_InvalidArg;
  if (msg_len < XSTUN_HEADER_SIZE || msg_len > XSTUN_MAX_MSG_SIZE) {
    return xErrno_InvalidArg;
  }
  if (mgr->count >= XSTUN_TXN_MAX) return xErrno_NoMemory;

  xStunTxn *txn = (xStunTxn *)calloc(1, sizeof(xStunTxn));
  if (!txn) return xErrno_NoMemory;

  /* Extract txn_id from the message */
  memcpy(txn->txn_id, msg_buf + 8, XSTUN_TXN_ID_SIZE);
  memcpy(txn->msg_buf, msg_buf, msg_len);
  txn->msg_len = msg_len;

  size_t addr_len = sockaddr_len(dest);
  if (addr_len == 0) {
    free(txn);
    return xErrno_InvalidArg;
  }
  memcpy(&txn->dest, dest, addr_len);

  txn->on_complete      = on_complete;
  txn->ctx              = cb_arg;
  txn->send_fn          = send_fn;
  txn->send_arg         = send_arg;
  txn->loop             = mgr->loop;
  txn->manager          = mgr;
  txn->retransmit_count = 0;
  txn->rto_ms           = XSTUN_INITIAL_RTO_MS;

  txn_schedule_retransmit(txn);
  if (!txn->timer) {
    free(txn);
    return xErrno_NoMemory;
  }
  xErrno err = send_fn(txn->msg_buf, txn->msg_len, dest, send_arg);
  if (err != xErrno_Ok) {
    xTimerStop(txn->timer);
    free(txn);
    return err;
  }

  mgr->txns[mgr->count++] = txn;
  return xErrno_Ok;
}

/* ───────────────────── Response Handling ───────────────────── */

bool xStunTxnMgrOnResponse(xStunTxnMgr *mgr, const xStunMsg *msg,
                           const uint8_t *raw_buf __attribute__((unused)),
                           size_t raw_len __attribute__((unused)), const struct sockaddr *from) {
  if (!mgr || !msg) return false;

  int idx = txn_find(mgr, msg->txn_id);
  if (idx < 0) return false; /* No matching transaction — silently discard */

  txn_finish(mgr, idx, msg, from);
  return true;
}
