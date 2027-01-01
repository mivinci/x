/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XUTP_UTP_PRIVATE_H
#define XUTP_UTP_PRIVATE_H

#include <stdlib.h>
#include <string.h>

#include <x/base/endian_private.h>
#include <x/utp/utp.h>

#define UTP_HEADER      20u
#define UTP_MTU         1400u
#define UTP_SECOND      UINT64_C(1000000000)
#define UTP_MAX_PACKETS 4096u
#define UTP_MIN_WINDOW  150u

enum {
  UTP_DATA,
  UTP_FIN,
  UTP_STATE,
  UTP_RESET,
  UTP_SYN
};

typedef struct UtpSegment {
  struct UtpSegment *next;
  uint64_t           sent;
  uint16_t           seq;
  uint16_t           length;
  uint16_t           pos;
  uint8_t            type;
  uint8_t            attempts;
  bool               acked;
  bool               retry;
  uint8_t            bytes[];
} UtpSegment;

typedef struct {
  UtpSegment *head;
  UtpSegment *tail;
  uint32_t    count;
} UtpQueue;

typedef struct {
  uint32_t value;
  uint64_t expires;
} UtpDelay;

typedef struct {
  xUtpConfig  config;
  xUtpStats   stats;
  uint64_t    now;
  uint64_t    rto;
  uint64_t    variance;
  uint64_t    next_probe;
  uint64_t    last_receive;
  uint64_t    last_loss;
  uint16_t    send_id;
  uint16_t    sequence;
  uint16_t    ack;
  uint16_t    last_ack;
  uint16_t    initial_ack;
  uint32_t    reply_delay;
  uint32_t    buffered;
  uint32_t    duplicates;
  UtpDelay    delays[12];
  UtpQueue    transmit;
  UtpQueue    ordered;
  UtpQueue    reordered;
  UtpSegment *pending;
  bool        accepting;
  bool        ack_pending;
  bool        borrowed;
  bool        probe;
  bool        fin_acked;
  uint8_t     datagram[UTP_HEADER + 34 + UTP_MTU];
} Utp;

static inline uint64_t utpAfter(uint64_t now, uint64_t delay) {
  return now >= UINT64_MAX - delay ? UINT64_MAX - 1 : now + delay;
}

static inline bool utpBefore(uint16_t a, uint16_t b) {
  return (uint16_t)(b - a) < 32768u && a != b;
}

static inline void utpFail(Utp *socket, xErrno error) {
  socket->stats.error = error;
  socket->stats.state = xUtpState_Failed;
}

XCAPI_LOCAL(void)
utpAcknowledge(Utp *socket, uint16_t ack, const uint8_t *sack, size_t size, uint32_t delay);
XCAPI_LOCAL(void) utpPop(UtpQueue *queue);

#endif // XUTP_UTP_PRIVATE_H
