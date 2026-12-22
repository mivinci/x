/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sctp_transport.c - SCTP over DTLS transport for WebRTC DataChannel
 */

#include "sctp_transport.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <usrsctp.h>

#include <x/base/map.h>
#include <x/base/thread.h>

#define XSCTP_DEFAULT_ASSOC_TIMEOUT_MS 10000
#define XSCTP_CALLBACK_BUDGET          (4 * 1024 * 1024)

/* DataChannels pair the incoming and outgoing streams with the same ID. */
enum {
  RESET_REQUESTED = 1,
  RESET_IN        = 2,
  RESET_OUT       = 4
};

/* usrsctp may call us on a timer thread, even during close. Give it a
 * non-recycled address token, never the storage of a transport. A post
 * carries just the token. The owner owns the packets even when a loop
 * shuts down without running its posts. */
typedef struct Packet {
  struct Packet *next;
  void          *data;
  size_t         size;
  uint32_t       ppid;
  uint16_t       stream;
  int            flags;
  bool           outbound;
  uint64_t       generation;
} Packet;

XDEF_STRUCT(xSctpTransport_) {
  xSctpTransportConf conf;
  struct socket     *sock;
  void              *id;
  bool               connected;
  bool               failed;
  xTimer             assoc_timer;
  size_t             buffered_amount;
  uint8_t            resets[XSCTP_MAX_STREAMS];

  /* Protected by registry_lock. */
  Packet  *head;
  Packet  *tail;
  size_t   queued;
  bool     overflow;
  uint64_t generation;

  /* Partial delivery interleaving is disabled on this socket. */
  uint8_t *partial;
  size_t   partial_size;
  uint16_t partial_stream;
  uint32_t partial_ppid;
};

static xOnce     once = X_ONCE_INIT;
static xMutex    registry_lock;
static xMap      registry;
static uintptr_t last_id;

static void dispatch(void *id);

static void release_packet(Packet *packet) {
  free(packet->data);
  free(packet);
}

static bool enqueue(void *id, Packet *packet) {
  bool accepted = false;
  xMutexLock(&registry_lock);
  xSctpTransport_ *t = xMapGet(registry, id);
  if (t && !t->overflow) {
    if (!t->head && xEventLoopPost(t->conf.loop, dispatch, id) != xErrno_Ok) {
      xMutexUnlock(&registry_lock);
      if (packet) release_packet(packet);
      return false;
    }
    if (!packet || packet->size > XSCTP_CALLBACK_BUDGET - t->queued ||
        sizeof(Packet) > XSCTP_CALLBACK_BUDGET - t->queued - packet->size) {
      t->overflow = true;
    } else {
      if (t->tail)
        t->tail->next = packet;
      else
        t->head = packet;
      t->tail = packet;
      t->queued += sizeof(Packet) + packet->size;
      packet->generation = t->generation;
      accepted           = true;
    }
  }
  xMutexUnlock(&registry_lock);
  if (!accepted && packet) release_packet(packet);
  return accepted;
}

static int sctp_output_cb(void *id, void *buf, size_t len, uint8_t tos, uint8_t set_df) {
  (void)tos;
  (void)set_df;
  Packet *p = calloc(1, sizeof(Packet));
  if (!p) return ENOMEM;
  p->data = malloc(len);
  if (!p->data) {
    free(p);
    return ENOMEM;
  }
  memcpy(p->data, buf, len);
  p->size     = len;
  p->outbound = true;
  return enqueue(id, p) ? 0 : EIO;
}

static int sctp_recv_cb(struct socket *sock, union sctp_sockstore addr, void *data, size_t len,
                        struct sctp_rcvinfo rcv, int flags, void *id) {
  (void)sock;
  (void)addr;
  Packet *p = calloc(1, sizeof(Packet));
  if (p) {
    p->data   = data;
    p->size   = len;
    p->stream = rcv.rcv_sid;
    p->ppid   = ntohl(rcv.rcv_ppid);
    p->flags  = flags;
  } else {
    free(data);
  }
  enqueue(id, p);
  return 1;
}

static void initialize(void) {
  xMutexInit(&registry_lock);
  registry = xMapCreate(xMapType_Hash, 16, xMapIntHash, xMapIntEq);
  usrsctp_init(0, sctp_output_cb, NULL);
  usrsctp_sysctl_set_sctp_ecn_enable(0);
  usrsctp_sysctl_set_sctp_nr_outgoing_streams_default(XSCTP_MAX_STREAMS);
}

static void state_change(xSctpTransport_ *t, bool connected) {
  if (t->failed || (connected && t->connected)) return;
  if (t->assoc_timer) {
    xTimerStop(t->assoc_timer);
    t->assoc_timer = NULL;
  }
  t->connected = connected;
  t->failed    = !connected;
  if (t->conf.on_state_change) t->conf.on_state_change(t, connected, t->conf.ctx);
}

static void stream_reset(xSctpTransport_ *t, const struct sctp_stream_reset_event *event) {
  if (event->strreset_length < sizeof(*event)) return;
  uint16_t flags = event->strreset_flags;
  if (flags & (SCTP_STREAM_RESET_DENIED | SCTP_STREAM_RESET_FAILED)) {
    state_change(t, false);
    return;
  }

  size_t count = (event->strreset_length - sizeof(*event)) / sizeof(uint16_t);
  void  *id    = t->id;
  for (size_t i = 0; i < count; ++i) {
    uint16_t sid = event->strreset_stream_list[i];
    if (sid >= XSCTP_MAX_STREAMS) continue;
    uint8_t *state = &t->resets[sid];
    if (flags & SCTP_STREAM_RESET_OUTGOING_SSN) *state |= RESET_OUT;
    if (flags & SCTP_STREAM_RESET_INCOMING_SSN) {
      *state |= RESET_IN;
      /* RFC 8831 section 6.7: answer a peer's reset with our own. Releasing
       * on the first notification loses the other direction's last data. */
      if (!(*state & (RESET_REQUESTED | RESET_OUT)) &&
          xSctpTransportCloseStream(t, sid) != xErrno_Ok) {
        state_change(t, false);
        return;
      }
    }
    if ((*state & (RESET_IN | RESET_OUT)) != (RESET_IN | RESET_OUT)) continue;
    *state = 0;
    if (!t->conf.on_stream_close) continue;
    t->conf.on_stream_close(t, sid, t->conf.ctx);
    /* A close callback can release the entire peer. */
    xMutexLock(&registry_lock);
    t = xMapGet(registry, id);
    xMutexUnlock(&registry_lock);
    if (!t) return;
  }
}

static void handle_notification(xSctpTransport_ *t, Packet *packet) {
  const union sctp_notification *notif = packet->data;
  if (packet->size < sizeof(notif->sn_header) || notif->sn_header.sn_length > packet->size) return;
  switch (notif->sn_header.sn_type) {
  case SCTP_ASSOC_CHANGE: {
    if (packet->size < sizeof(struct sctp_assoc_change)) return;
    uint16_t state = notif->sn_assoc_change.sac_state;
    if (state != SCTP_RESTART) state_change(t, state == SCTP_COMM_UP);
    break;
  }
  case SCTP_SENDER_DRY_EVENT:
    /* A later send may have overtaken this queued notification. */
    if (packet->generation == t->generation) {
      t->buffered_amount = 0;
      if (t->conf.on_buffered_amount_low) t->conf.on_buffered_amount_low(t, t->conf.ctx);
    }
    break;
  case SCTP_STREAM_RESET_EVENT:
    stream_reset(t, &notif->sn_strreset_event);
    break;
  }
}

static void deliver(xSctpTransport_ *t, Packet *packet) {
  if (t->failed) return;
  if (!packet->data) {
    state_change(t, false);
    return;
  }
  if (packet->outbound) {
    if (xDtlsTransportSend(t->conf.dtls, packet->data, packet->size) != xErrno_Ok)
      state_change(t, false);
    return;
  }
  if (packet->flags & MSG_NOTIFICATION) {
    handle_notification(t, packet);
    return;
  }
  if (!t->conf.on_data) return;
  if (packet->size > XSCTP_MAX_MESSAGE - t->partial_size ||
      (t->partial_size &&
       (packet->stream != t->partial_stream || packet->ppid != t->partial_ppid))) {
    state_change(t, false);
    return;
  }
  if (t->partial_size || !(packet->flags & MSG_EOR)) {
    if (!t->partial) {
      t->partial = malloc(XSCTP_MAX_MESSAGE);
      if (!t->partial) {
        state_change(t, false);
        return;
      }
    }
    t->partial_stream = packet->stream;
    t->partial_ppid   = packet->ppid;
    memcpy(t->partial + t->partial_size, packet->data, packet->size);
    t->partial_size += packet->size;
    if (!(packet->flags & MSG_EOR)) return;
    size_t size     = t->partial_size;
    t->partial_size = 0;
    t->conf.on_data(t, packet->stream, packet->ppid, t->partial, size, t->conf.ctx);
    return;
  }
  t->conf.on_data(t, packet->stream, packet->ppid, packet->data, packet->size, t->conf.ctx);
}

static void dispatch(void *id) {
  xMutexLock(&registry_lock);
  xSctpTransport_ *t = xMapGet(registry, id);
  if (!t) {
    xMutexUnlock(&registry_lock);
    return;
  }
  Packet *p = t->head;
  t->head = t->tail = NULL;
  t->queued         = 0;
  bool overflow     = t->overflow;
  xMutexUnlock(&registry_lock);
  if (overflow) {
    state_change(t, false);
    t = NULL;
  }
  while (p) {
    Packet *next = p->next;
    if (t) deliver(t, p);
    release_packet(p);
    p = next;
    if (t && p) {
      xMutexLock(&registry_lock);
      t = xMapGet(registry, id);
      xMutexUnlock(&registry_lock);
    }
  }
}

static void assoc_timeout_cb(void *arg) {
  xSctpTransport_ *t = arg;
  t->assoc_timer     = NULL;
  if (!t->connected) state_change(t, false);
}

xSctpTransport xSctpTransportCreate(const xSctpTransportConf *conf) {
  if (!conf || !conf->loop || !conf->dtls) return NULL;
  xOnceCall(&once, initialize);
  if (!registry) return NULL;
  xSctpTransport_ *t = calloc(1, sizeof(xSctpTransport_));
  if (!t) return NULL;
  t->conf = *conf;
  if (!t->conf.local_port) t->conf.local_port = XSCTP_DEFAULT_PORT;
  if (!t->conf.remote_port) t->conf.remote_port = XSCTP_DEFAULT_PORT;
  if (!t->conf.assoc_timeout_ms) t->conf.assoc_timeout_ms = XSCTP_DEFAULT_ASSOC_TIMEOUT_MS;

  xMutexLock(&registry_lock);
  if (last_id != UINTPTR_MAX) t->id = (void *)++last_id;
  bool registered = t->id && xMapSet(registry, t->id, t) == xErrno_Ok;
  xMutexUnlock(&registry_lock);
  if (!registered) {
    free(t);
    return NULL;
  }
  usrsctp_register_address(t->id);
  t->sock = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP, sctp_recv_cb, NULL, 0, t->id);
  if (!t->sock) goto fail;

  struct sctp_assoc_value av;
  av.assoc_id    = SCTP_ALL_ASSOC;
  av.assoc_value = SCTP_ENABLE_RESET_STREAM_REQ | SCTP_ENABLE_CHANGE_ASSOC_REQ;
  if (usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_ENABLE_STREAM_RESET, &av, sizeof(av)) < 0)
    goto fail;
  struct sctp_event event = {0};
  event.se_assoc_id       = SCTP_ALL_ASSOC;
  event.se_on             = 1;
  const uint16_t types[]  = {SCTP_ASSOC_CHANGE, SCTP_STREAM_RESET_EVENT, SCTP_SENDER_DRY_EVENT};
  for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
    event.se_type = types[i];
    if (usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_EVENT, &event, sizeof(event)) < 0) goto fail;
  }

  /* Keep each DTLS record within the UDP path MTU. A single assembly
   * buffer suffices when partial deliveries cannot interleave. */
  struct sctp_paddrparams path = {0};
  path.spp_address.ss_family   = AF_CONN;
  path.spp_flags               = SPP_PMTUD_DISABLE;
  path.spp_pathmtu             = 1152;
  int           off            = 0;
  int           on             = 1;
  struct linger linger         = {1, 0};
  if (usrsctp_set_non_blocking(t->sock, 1) < 0 ||
      usrsctp_setsockopt(t->sock, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) < 0 ||
      usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_NODELAY, &on, sizeof(on)) < 0 ||
      usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_FRAGMENT_INTERLEAVE, &off, sizeof(off)) < 0 ||
      usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &path, sizeof(path)) < 0)
    goto fail;
  return t;
fail:
  xSctpTransportDestroy(t);
  return NULL;
}

void xSctpTransportDestroy(xSctpTransport transport) {
  xSctpTransport_ *t = transport;
  if (!t) return;
  if (t->assoc_timer) xTimerStop(t->assoc_timer);
  xMutexLock(&registry_lock);
  xMapDel(registry, t->id);
  xMutexUnlock(&registry_lock);
  if (t->sock) usrsctp_close(t->sock);
  usrsctp_deregister_address(t->id);
  while (t->head) {
    Packet *packet = t->head;
    t->head        = packet->next;
    release_packet(packet);
  }
  free(t->partial);
  free(t);
}

xErrno xSctpTransportStart(xSctpTransport transport) {
  xSctpTransport_ *t = transport;
  if (!t) return xErrno_InvalidArg;
  if (t->assoc_timer || t->connected || t->failed) return xErrno_InvalidState;

  /* WebRTC uses simultaneous open on the two ends of one DTLS connection. */
  struct sockaddr_conn addr = {0};
  addr.sconn_family         = AF_CONN;
  addr.sconn_port           = htons(t->conf.local_port);
  addr.sconn_addr           = t->id;
#if defined(__APPLE__) || defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || \
  defined(__OpenBSD__) || defined(__NetBSD__)
  addr.sconn_len = sizeof(addr);
#endif
  if (usrsctp_bind(t->sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) return xErrno_SysError;
  addr.sconn_port = htons(t->conf.remote_port);
  if (usrsctp_connect(t->sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 && errno != EINPROGRESS)
    return xErrno_SysError;
  t->assoc_timer = xTimerStart(assoc_timeout_cb, t, NULL, t->conf.assoc_timeout_ms, 0);
  return t->assoc_timer ? xErrno_Ok : xErrno_NoMemory;
}

xErrno xSctpTransportSend(xSctpTransport transport, uint16_t stream_id, uint32_t ppid,
                          const uint8_t *data, size_t len, bool ordered) {
  return xSctpTransportSendEx(transport, stream_id, ppid, data, len, ordered, 0, 0);
}

xErrno xSctpTransportSendEx(xSctpTransport transport, uint16_t stream_id, uint32_t ppid,
                            const uint8_t *data, size_t len, bool ordered, uint16_t max_retransmits,
                            uint16_t max_packet_life_time) {
  xSctpTransport_ *t = transport;
  if (!t || !data || !t->connected || stream_id >= XSCTP_MAX_STREAMS ||
      (max_retransmits && max_packet_life_time))
    return xErrno_InvalidArg;
  if (len > XSCTP_MAX_MESSAGE ||
      (ppid != XSCTP_PPID_DCEP && t->conf.max_message_size && len > t->conf.max_message_size))
    return xErrno_InvalidArg;
  if (t->resets[stream_id]) return xErrno_InvalidState;
  struct sctp_sendv_spa spa  = {0};
  spa.sendv_flags            = SCTP_SEND_SNDINFO_VALID;
  spa.sendv_sndinfo.snd_sid  = stream_id;
  spa.sendv_sndinfo.snd_ppid = htonl(ppid);
  if (!ordered) spa.sendv_sndinfo.snd_flags = SCTP_UNORDERED;
  if (max_retransmits || max_packet_life_time) {
    spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
    spa.sendv_prinfo.pr_policy = max_retransmits ? SCTP_PR_SCTP_RTX : SCTP_PR_SCTP_TTL;
    spa.sendv_prinfo.pr_value  = max_retransmits ? max_retransmits : max_packet_life_time;
  }
  ssize_t sent = usrsctp_sendv(t->sock, data, len, NULL, 0, &spa, sizeof(spa), SCTP_SENDV_SPA, 0);
  if (sent < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? xErrno_Again : xErrno_SysError;
  if ((size_t)sent != len) return xErrno_SysError;
  t->buffered_amount += len;
  xMutexLock(&registry_lock);
  ++t->generation;
  xMutexUnlock(&registry_lock);
  return xErrno_Ok;
}

xErrno xSctpTransportFeedInput(xSctpTransport transport, const uint8_t *data, size_t len) {
  if (!transport || !data || len == 0) return xErrno_InvalidArg;
  xSctpTransport_ *t = (xSctpTransport_ *)transport;

  usrsctp_conninput(t->id, data, len, 0);
  return xErrno_Ok;
}

xErrno xSctpTransportCloseStream(xSctpTransport transport, uint16_t stream_id) {
  if (!transport || stream_id >= XSCTP_MAX_STREAMS) return xErrno_InvalidArg;
  xSctpTransport_ *t = (xSctpTransport_ *)transport;

  if (!t->sock) return xErrno_InvalidState;
  if (!t->connected) return xErrno_InvalidState;
  if (t->resets[stream_id] & RESET_REQUESTED) return xErrno_Ok;

  /* sctp_reset_streams uses a flexible array member for srs_stream_list[],
   * so we must allocate enough space for the base struct + 1 stream ID. */
  size_t                     srs_size = sizeof(struct sctp_reset_streams) + sizeof(uint16_t);
  struct sctp_reset_streams *srs      = (struct sctp_reset_streams *)calloc(1, srs_size);
  if (!srs) return xErrno_NoMemory;

  srs->srs_flags          = SCTP_STREAM_RESET_OUTGOING;
  srs->srs_number_streams = 1;
  srs->srs_stream_list[0] = stream_id;

  int ret = usrsctp_setsockopt(t->sock, IPPROTO_SCTP, SCTP_RESET_STREAMS, srs, (socklen_t)srs_size);
  free(srs);
  if (ret != 0) return xErrno_SysError;
  t->resets[stream_id] |= RESET_REQUESTED;
  return xErrno_Ok;
}

size_t xSctpTransportGetBufferedAmount(xSctpTransport transport) {
  if (!transport) return 0;
  xSctpTransport_ *t = (xSctpTransport_ *)transport;
  return t->buffered_amount;
}

bool xSctpTransportIsConnected(xSctpTransport transport) {
  if (!transport) return false;
  xSctpTransport_ *t = (xSctpTransport_ *)transport;
  return t->connected;
}
