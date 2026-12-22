/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * peer_connection.c - WebRTC PeerConnection orchestration
 *
 * Owns and drives the protocol stack:
 *   xIceAgent → xDtlsTransport → xSctpTransport → xDataChannelMgr
 */

#include "peer_connection.h"

#include "ice_agent_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

#include <x/base/log.h>

/* ───────────────────── Internal Structure ───────────────────── */

XDEF_STRUCT(xPeerConnection_) {
  xPeerConnectionConf  conf;
  xEventLoop           loop;
  xPeerConnectionState state;

  /* Protocol stack (owned) */
  xIceAgent       ice;
  xDtlsTransport  dtls;
  xSctpTransport  sctp;
  xDataChannelMgr dc_mgr;

  /* Negotiation state */
  bool is_offerer; /**< true if we created the offer.        */
  bool gathering_started;
  bool remote_set;

  /* Remote DTLS parameters (parsed from remote SDP) */
  char     mid[XSDP_MAX_MID_LEN];
  uint8_t  remote_fingerprint[XDTLS_FINGERPRINT_SIZE];
  uint16_t remote_sctp_port;
  uint64_t remote_max_message_size;

  /* Local DTLS role (derived from negotiation) */
  xDtlsRole dtls_role;
  uint16_t  local_sctp_port;

  /* The one DTLS transport owns the certificate advertised in every description. */
  char local_fingerprint_str[XSDP_MAX_FINGERPRINT_LEN];

  /* Pending DataChannels (created before SCTP is ready) */
  xDataChannelConf pending_channels[XDC_MAX_CHANNELS];
  int              pending_channel_count;
};

/* ───────────────────── Helpers ───────────────────── */

static void set_state(xPeerConnection_ *pc, xPeerConnectionState new_state) {
  if (pc->state == new_state) return;
  pc->state = new_state;
  if (pc->conf.on_state_change) {
    pc->conf.on_state_change((xPeerConnection)pc, new_state, pc->conf.ctx);
  }
}

/* ───────────────────── Forward Declarations ───────────────────── */

/* DTLS ↔ ICE glue */
static void   pc_ice_dtls_input(const uint8_t *data, size_t len, const struct sockaddr *from,
                                void *arg);
static xErrno pc_dtls_send(const uint8_t *data, size_t len, void *arg);

/* DTLS callbacks */
static void pc_dtls_state_changed(xDtlsTransport transport, xDtlsState state, void *arg);
static void pc_dtls_data_received(xDtlsTransport transport, const uint8_t *data, size_t len,
                                  void *arg);

/* SCTP callbacks */
static void pc_sctp_state_changed(xSctpTransport transport, bool connected, void *arg);
static void pc_sctp_data_received(xSctpTransport transport, uint16_t stream_id, uint32_t ppid,
                                  const uint8_t *data, size_t len, void *arg);
static void pc_sctp_stream_closed(xSctpTransport transport, uint16_t stream_id, void *arg);
static void pc_sctp_buffered_amount_low(xSctpTransport transport, void *arg);

/* DataChannel callback */
static void pc_on_remote_datachannel(xDataChannelMgr mgr, xDataChannel channel, void *arg);
static void pc_dc_open_wrapper(xDataChannel channel, void *ctx);
static void pc_dc_message_wrapper(xDataChannel channel, xDataChannelMsgType type,
                                  const uint8_t *data, size_t len, void *ctx);
static void pc_dc_close_wrapper(xDataChannel channel, void *ctx);

/* ───────────────────── ICE Callbacks ───────────────────── */

static void on_ice_state_change(xIceAgent agent, xIceState state, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)agent;

  switch (state) {
  case xIceState_Checking:
    set_state(pc, xPeerConnectionState_Connecting);
    break;

  case xIceState_Connected:
  case xIceState_Completed:
    /* ICE connected — reuse the DTLS transport created during
     * createOffer / createAnswer and start the handshake.
     * The transport was created early to lock in the certificate
     * whose fingerprint was advertised in the SDP. */
    if (!pc->dtls || !pc->remote_set) {
      XDEBUG("[dtls] ERROR: no DTLS transport at ICE connected");
      set_state(pc, xPeerConnectionState_Failed);
      return;
    }

    {
      xDtlsRole role = xDtlsTransportGetRole(pc->dtls);
      XDEBUG("[dtls] starting handshake role=%s", role == xDtlsRole_Active ? "active" : "passive");
      (void)role;
    }

    if (xDtlsTransportGetState(pc->dtls) == xDtlsState_New &&
        xDtlsTransportStart(pc->dtls) != xErrno_Ok)
      set_state(pc, xPeerConnectionState_Failed);
    break;

  case xIceState_Failed:
    set_state(pc, xPeerConnectionState_Failed);
    break;

  case xIceState_Closed:
    set_state(pc, xPeerConnectionState_Closed);
    break;

  default:
    break;
  }
}

static void on_ice_candidate(xIceAgent agent, const char *candidate_sdp, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)agent;

  if (pc->conf.on_ice_candidate) {
    pc->conf.on_ice_candidate((xPeerConnection)pc, candidate_sdp, pc->conf.ctx);
  }
}

/* ───────────────────── DTLS ↔ ICE Glue ───────────────────── */

/**
 * @brief ICE demux feeds DTLS packets into the DTLS transport.
 */
static void pc_ice_dtls_input(const uint8_t *data, size_t len, const struct sockaddr *from,
                              void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)from;
  XDEBUG("[dtls] received %zu bytes from ICE", len);
  if (pc->dtls) {
    xDtlsTransportFeedInput(pc->dtls, data, len);
  }
}

/**
 * @brief DTLS transport sends encrypted records through ICE.
 */
static xErrno pc_dtls_send(const uint8_t *data, size_t len, void *arg) {
  xPeerConnection_ *pc  = (xPeerConnection_ *)arg;
  xErrno            err = xIceAgentSend(pc->ice, data, len);
  XDEBUG("[dtls] sending %zu bytes via ICE -> %s", len, err == xErrno_Ok ? "ok" : "FAIL");
  return err;
}

/* ───────────────────── DTLS Callbacks ───────────────────── */

static void pc_dtls_state_changed(xDtlsTransport transport, xDtlsState state, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;

  XDEBUG("[dtls] state changed to %d (2=connected, 3=failed)", (int)state);

  if (state == xDtlsState_Connected) {
    /* DTLS connected — start SCTP */
    uint16_t local_port  = pc->local_sctp_port ? pc->local_sctp_port : XSCTP_DEFAULT_PORT;
    uint16_t remote_port = pc->remote_sctp_port ? pc->remote_sctp_port : XSCTP_DEFAULT_PORT;

    xSctpTransportConf sctp_conf;
    memset(&sctp_conf, 0, sizeof(sctp_conf));
    sctp_conf.loop                   = pc->loop;
    sctp_conf.dtls                   = pc->dtls;
    sctp_conf.is_client              = (pc->dtls_role == xDtlsRole_Active);
    sctp_conf.local_port             = local_port;
    sctp_conf.remote_port            = remote_port;
    sctp_conf.max_message_size       = (size_t)xPeerConnectionGetMaxMessageSize(pc);
    sctp_conf.on_state_change        = pc_sctp_state_changed;
    sctp_conf.on_data                = pc_sctp_data_received;
    sctp_conf.on_stream_close        = pc_sctp_stream_closed;
    sctp_conf.on_buffered_amount_low = pc_sctp_buffered_amount_low;
    sctp_conf.ctx                    = pc;

    pc->sctp = xSctpTransportCreate(&sctp_conf);
    if (!pc->sctp || xSctpTransportStart(pc->sctp) != xErrno_Ok) {
      set_state(pc, xPeerConnectionState_Failed);
    }
  } else if (state == xDtlsState_Failed) {
    set_state(pc, xPeerConnectionState_Failed);
  }
}

static void pc_dtls_data_received(xDtlsTransport transport, const uint8_t *data, size_t len,
                                  void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;
  XDEBUG("[sctp] feeding %zu bytes from DTLS, sctp=%p", len, (void *)pc->sctp);
  if (pc->sctp) {
    xSctpTransportFeedInput(pc->sctp, data, len);
  }
}

/* ───────────────────── SCTP Callbacks ───────────────────── */

static void pc_sctp_state_changed(xSctpTransport transport, bool connected, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;

  if (connected) {
    /* SCTP connected — create DataChannel manager */
    xDataChannelMgrConf dc_conf;
    memset(&dc_conf, 0, sizeof(dc_conf));
    dc_conf.sctp           = pc->sctp;
    dc_conf.on_remote_open = pc_on_remote_datachannel;
    dc_conf.on_open        = pc_dc_open_wrapper;
    dc_conf.on_message     = pc_dc_message_wrapper;
    dc_conf.on_close       = pc_dc_close_wrapper;
    dc_conf.ctx            = pc;

    pc->dc_mgr = xDataChannelMgrCreate(&dc_conf);
    if (!pc->dc_mgr) {
      set_state(pc, xPeerConnectionState_Failed);
      return;
    }
    xDataChannelMgrSetRole(pc->dc_mgr, pc->dtls_role == xDtlsRole_Active);

    /* Open any pending DataChannels */
    for (int i = 0; i < pc->pending_channel_count; i++) {
      if (!xDataChannelCreate(pc->dc_mgr, &pc->pending_channels[i])) {
        set_state(pc, xPeerConnectionState_Failed);
        return;
      }
    }
    pc->pending_channel_count = 0;

    set_state(pc, xPeerConnectionState_Connected);
  } else {
    set_state(pc, pc->dc_mgr ? xPeerConnectionState_Disconnected : xPeerConnectionState_Failed);
  }
}

static void pc_sctp_data_received(xSctpTransport transport, uint16_t stream_id, uint32_t ppid,
                                  const uint8_t *data, size_t len, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;
  if (pc->dc_mgr) {
    xDataChannelMgrOnData(pc->dc_mgr, stream_id, ppid, data, len);
  }
}

static void pc_sctp_stream_closed(xSctpTransport transport, uint16_t stream_id, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;
  if (pc->dc_mgr) {
    xDataChannelMgrOnStreamClose(pc->dc_mgr, stream_id);
  }
}

static void pc_sctp_buffered_amount_low(xSctpTransport transport, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)transport;
  if (pc->dc_mgr) {
    xDataChannelMgrOnBufferedAmountLow(pc->dc_mgr);
  }
}

/* ───────────────────── DataChannel Callback Wrappers ───────────────────── */

/**
 * @brief Wrapper for user's on_dc_open callback.
 * The DataChannelMgr ctx is set to `pc`, so we extract the user ctx from it.
 */
static void pc_dc_open_wrapper(xDataChannel channel, void *ctx) {
  xPeerConnection_ *pc = (xPeerConnection_ *)ctx;
  if (pc->conf.on_dc_open) {
    pc->conf.on_dc_open(channel, pc->conf.ctx);
  }
}

static void pc_dc_message_wrapper(xDataChannel channel, xDataChannelMsgType type,
                                  const uint8_t *data, size_t len, void *ctx) {
  xPeerConnection_ *pc = (xPeerConnection_ *)ctx;
  if (pc->conf.on_dc_message) {
    pc->conf.on_dc_message(channel, type, data, len, pc->conf.ctx);
  }
}

static void pc_dc_close_wrapper(xDataChannel channel, void *ctx) {
  xPeerConnection_ *pc = (xPeerConnection_ *)ctx;
  if (pc->conf.on_dc_close) {
    pc->conf.on_dc_close(channel, pc->conf.ctx);
  }
}

static void pc_on_remote_datachannel(xDataChannelMgr mgr, xDataChannel channel, void *arg) {
  xPeerConnection_ *pc = (xPeerConnection_ *)arg;
  (void)mgr;
  if (pc->conf.on_datachannel) {
    pc->conf.on_datachannel((xPeerConnection)pc, channel, pc->conf.ctx);
  }
}

/* ───────────────────── Public API ───────────────────── */

xPeerConnection xPeerConnectionCreate(const xPeerConnectionConf *conf) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || !conf) return NULL;

  xPeerConnection_ *pc = (xPeerConnection_ *)calloc(1, sizeof(xPeerConnection_));
  if (!pc) return NULL;

  /* The ICE agent owns the server settings. Retain only callback state. */
  pc->conf.on_state_change    = conf->on_state_change;
  pc->conf.on_ice_candidate   = conf->on_ice_candidate;
  pc->conf.on_datachannel     = conf->on_datachannel;
  pc->conf.on_dc_open         = conf->on_dc_open;
  pc->conf.on_dc_message      = conf->on_dc_message;
  pc->conf.on_dc_close        = conf->on_dc_close;
  pc->conf.ctx                = conf->ctx;
  pc->loop            = loop;
  pc->state           = xPeerConnectionState_New;
  pc->local_sctp_port = conf->sctp_port ? conf->sctp_port : XSCTP_DEFAULT_PORT;
  pc->remote_max_message_size = XSCTP_MAX_MESSAGE;
  strcpy(pc->mid, "0");

  /* Create ICE agent — pure ICE, no DTLS pollution */
  xIceConf ice_conf;
  memset(&ice_conf, 0, sizeof(ice_conf));
  ice_conf.role            = xIceRole_Controlling; /* Will be set by offer/answer */
  ice_conf.enable_ipv6     = conf->enable_ipv6;
  ice_conf.stun_server     = conf->stun_server;
  ice_conf.turn_server     = conf->turn_server;
  ice_conf.turn_username   = conf->turn_username;
  ice_conf.turn_password   = conf->turn_password;
  ice_conf.on_state_change = on_ice_state_change;
  ice_conf.on_candidate    = on_ice_candidate;
  ice_conf.on_data         = NULL; /* Raw data goes through DTLS, not directly */
  ice_conf.ctx             = pc;

  pc->ice = xIceAgentCreate(&ice_conf);
  if (!pc->ice) {
    free(pc);
    return NULL;
  }

  return (xPeerConnection)pc;
}

void xPeerConnectionDestroy(xPeerConnection handle) {
  if (!handle) return;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;

  /* Tear down in reverse order */
  if (pc->dc_mgr) {
    xDataChannelMgrDestroy(pc->dc_mgr);
    pc->dc_mgr = NULL;
  }
  if (pc->sctp) {
    xSctpTransportDestroy(pc->sctp);
    pc->sctp = NULL;
  }
  if (pc->dtls) {
    xDtlsTransportDestroy(pc->dtls);
    pc->dtls = NULL;
  }
  if (pc->ice) {
    xIceAgentDestroy(pc->ice);
    pc->ice = NULL;
  }

  set_state(pc, xPeerConnectionState_Closed);
  free(pc);
}

/* Keep one certificate for the entire negotiation. Only the role changes
 * when an answer arrives. Gather after installing the transport so an ICE
 * state callback can start it immediately. */
static char *local_description(xPeerConnection_ *pc, bool offer) {
  if (!pc || (offer && pc->remote_set) || (!offer && (!pc->remote_set || pc->is_offerer)))
    return NULL;
  pc->is_offerer = offer;
  if (offer) pc->dtls_role = xDtlsRole_Passive;
  if (!pc->dtls) {
    xDtlsTransportConf conf = {0};
    conf.loop               = pc->loop;
    conf.role               = pc->dtls_role;
    conf.send_fn            = pc_dtls_send;
    conf.send_arg           = pc;
    conf.on_state_change    = pc_dtls_state_changed;
    conf.on_data            = pc_dtls_data_received;
    conf.ctx                = pc;
    if (pc->remote_set) {
      conf.verify_fingerprint = true;
      memcpy(conf.remote_fingerprint, pc->remote_fingerprint, sizeof(conf.remote_fingerprint));
    }
    pc->dtls = xDtlsTransportCreate(&conf);
    if (!pc->dtls) return NULL;
    xIceAgentSetDtlsInputCallback(pc->ice, pc_ice_dtls_input, pc);

    char fingerprint[XDTLS_FINGERPRINT_STR_SIZE];
    if (xDtlsTransportGetFingerprintStr(pc->dtls, fingerprint) != xErrno_Ok) return NULL;
    snprintf(pc->local_fingerprint_str, sizeof(pc->local_fingerprint_str), "sha-256 %s",
             fingerprint);
  }
  if (!pc->gathering_started) {
    if (xIceAgentGather(pc->ice) != xErrno_Ok) return NULL;
    pc->gathering_started = true;
  }
  int                  count      = 0;
  const xIceCandidate *candidates = xIceAgentGetLocalCandidates(pc->ice, &count);
  xIceSdpSetup         setup      = xIceSdpSetup_Actpass;
  if (!offer)
    setup = pc->dtls_role == xDtlsRole_Active ? xIceSdpSetup_Active : xIceSdpSetup_Passive;
  char *sdp = malloc(XSDP_MAX_SIZE);
  if (!sdp) return NULL;
  int len = xIceSdpEncodeWebRTC(xIceAgentGetUfrag(pc->ice), xIceAgentGetPwd(pc->ice), candidates,
                                count, true, pc->local_fingerprint_str, setup, pc->mid,
                                pc->local_sctp_port, sdp, XSDP_MAX_SIZE);
  if (len < 0 || len >= XSDP_MAX_SIZE) {
    free(sdp);
    return NULL;
  }
  sdp[len] = '\0';
  return sdp;
}

char *xPeerConnectionCreateOffer(xPeerConnection handle) {
  return local_description(handle, true);
}

char *xPeerConnectionCreateAnswer(xPeerConnection handle) {
  return local_description(handle, false);
}

xErrno xPeerConnectionSetLocalDescription(xPeerConnection handle, const char *sdp) {
  xPeerConnection_ *pc = handle;
  if (!pc || !sdp) return xErrno_InvalidArg;
  if (!pc->gathering_started) {
    xErrno err = xIceAgentGather(pc->ice);
    if (err != xErrno_Ok) return err;
    pc->gathering_started = true;
  }
  return xErrno_Ok;
}

static xErrno apply_remote(xPeerConnection_ *pc, const xIceSdp *parsed) {
  const char *fp = parsed->fingerprint;
  if (!parsed->is_webrtc || strncasecmp(fp, "sha-256 ", 8) != 0 ||
      strlen(fp + 8) != XDTLS_FINGERPRINT_SIZE * 3 - 1 || !parsed->sctp_port ||
      (pc->is_offerer && parsed->setup == xIceSdpSetup_Actpass))
    return xErrno_InvalidArg;
  for (size_t i = 2; i < XDTLS_FINGERPRINT_SIZE * 3 - 1; i += 3) {
    if (fp[8 + i] != ':') return xErrno_InvalidArg;
  }
  if (xDtlsFingerprintFromStr(fp + 8, pc->remote_fingerprint) != xErrno_Ok)
    return xErrno_InvalidArg;
  pc->dtls_role = parsed->setup == xIceSdpSetup_Active ? xDtlsRole_Passive : xDtlsRole_Active;
  if (pc->dtls) {
    xErrno err = xDtlsTransportSetRole(pc->dtls, pc->dtls_role);
    if (err != xErrno_Ok) return err;
    err = xDtlsTransportSetRemoteFingerprint(pc->dtls, pc->remote_fingerprint);
    if (err != xErrno_Ok) return err;
  }
  if (parsed->mid[0]) memcpy(pc->mid, parsed->mid, sizeof(pc->mid));
  pc->remote_sctp_port        = parsed->sctp_port;
  pc->remote_max_message_size = parsed->max_message_size;
  return xErrno_Ok;
}

xErrno xPeerConnectionSetRemoteDescription(xPeerConnection handle, const char *sdp) {
  xPeerConnection_ *pc = handle;
  if (!pc || !sdp) return xErrno_InvalidArg;
  if (pc->remote_set) return xErrno_InvalidState;
  /* Keep the candidate array off the fiber stack and decode it only once. */
  xIceSdp *parsed = malloc(sizeof(*parsed));
  if (!parsed) return xErrno_NoMemory;
  xErrno err = xIceSdpDecode(sdp, strlen(sdp), parsed);
  if (err == xErrno_Ok) err = apply_remote(pc, parsed);
  if (err == xErrno_Ok) {
    pc->remote_set = true;
    xIceAgentSetRole(pc->ice, pc->is_offerer ? xIceRole_Controlling : xIceRole_Controlled);
    xIceAgentApplyRemoteDescription(pc->ice, parsed);
  }
  free(parsed);
  return err;
}

uint64_t xPeerConnectionGetMaxMessageSize(xPeerConnection handle) {
  xPeerConnection_ *pc = handle;
  if (!pc) return 0;
  uint64_t limit = pc->remote_max_message_size;
  return limit && limit < XSCTP_MAX_MESSAGE ? limit : XSCTP_MAX_MESSAGE;
}

xErrno xPeerConnectionAddIceCandidate(xPeerConnection handle, const char *candidate_sdp) {
  if (!handle || !candidate_sdp) return xErrno_InvalidArg;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return xIceAgentAddRemoteCandidate(pc->ice, candidate_sdp);
}

xDataChannel xPeerConnectionCreateDataChannel(xPeerConnection         handle,
                                              const xDataChannelConf *conf) {
  xPeerConnection_ *pc = handle;
  if (!pc || !conf || (conf->max_retransmits && conf->max_packet_life_time)) return NULL;
  xDataChannelConf channel = *conf;
  /* Never pass a per-channel context to a callback expecting a peer. */
  if (!channel.on_open && !channel.on_message && !channel.on_close && !channel.on_error &&
      !channel.on_buffered_amount_low) {
    channel.on_open    = pc_dc_open_wrapper;
    channel.on_message = pc_dc_message_wrapper;
    channel.on_close   = pc_dc_close_wrapper;
    channel.ctx        = pc;
  }
  if (pc->dc_mgr) return xDataChannelCreate(pc->dc_mgr, &channel);
  if (pc->pending_channel_count < XDC_MAX_CHANNELS)
    pc->pending_channels[pc->pending_channel_count++] = channel;
  return NULL;
}

/* ───────────────────── Accessors ───────────────────── */

xPeerConnectionState xPeerConnectionGetState(xPeerConnection handle) {
  if (!handle) return xPeerConnectionState_Closed;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return pc->state;
}

xIceAgent xPeerConnectionGetIceAgent(xPeerConnection handle) {
  if (!handle) return NULL;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return pc->ice;
}

xDtlsTransport xPeerConnectionGetDtlsTransport(xPeerConnection handle) {
  if (!handle) return NULL;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return pc->dtls;
}

xSctpTransport xPeerConnectionGetSctpTransport(xPeerConnection handle) {
  if (!handle) return NULL;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return pc->sctp;
}

xDataChannelMgr xPeerConnectionGetDataChannelMgr(xPeerConnection handle) {
  if (!handle) return NULL;
  xPeerConnection_ *pc = (xPeerConnection_ *)handle;
  return pc->dc_mgr;
}
