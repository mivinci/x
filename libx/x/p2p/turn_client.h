/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * turn_client.h - TURN client (RFC 5766)
 */

#ifndef XP2P_TURN_CLIENT_H
#define XP2P_TURN_CLIENT_H

#include "ice_private.h"
#include "stun_txn.h"
#include "turn_channel.h"

#include <x/base/base.h>

/** Maximum number of TURN permissions. */
#define XTURN_MAX_PERMISSIONS 16

/** Maximum number of TURN channel bindings. */
#define XTURN_MAX_CHANNELS 8

/**
 * @brief TURN client state.
 */
typedef enum {
  xTurnState_Idle = 0,
  xTurnState_Allocating,
  xTurnState_Allocated,
  xTurnState_Failed,
} xTurnState;

/**
 * @brief Callback when TURN allocation succeeds.
 *
 * @param relayed_addr  The relayed address (TURN server's allocation).
 * @param mapped_addr   The server-reflexive address.
 * @param lifetime      Allocation lifetime in seconds.
 * @param arg           User argument.
 */
typedef void (*xTurnOnAllocated)(const struct sockaddr *relayed_addr,
                                 const struct sockaddr *mapped_addr, uint32_t lifetime, void *arg);

/**
 * @brief Callback when TURN allocation fails.
 */
typedef void (*xTurnOnFailed)(xErrno err, void *arg);

/**
 * @brief Callback when data is received via TURN relay.
 */
typedef void (*xTurnOnData)(const uint8_t *data, size_t len, const struct sockaddr *from,
                            void *arg);

/**
 * @brief TURN client configuration.
 */
XDEF_STRUCT(xTurnConfig) {
  struct sockaddr_storage server;              /**< TURN server address.          */
  char username[XTURN_MAX_CREDENTIAL_LEN + 1]; /**< Long-term credential username.*/
  char password[XTURN_MAX_CREDENTIAL_LEN + 1]; /**< Long-term credential password.*/

  xStunTxnSendFunc send_fn;  /**< Send function.                */
  void            *send_arg; /**< Send function argument.       */

  xTurnOnAllocated on_allocated; /**< Allocation success callback.  */
  xTurnOnFailed    on_failed;    /**< Allocation failure callback.  */
  xTurnOnData      on_data;      /**< Data received callback.       */
  void            *ctx;          /**< User argument for callbacks.         */
};

/**
 * @brief Permission for one peer IP address.
 *
 * Its slot stays in place for the lifetime of the client. The slot owns one
 * renewal timer and at most one transaction, which both refer back to it.
 */
XDEF_STRUCT(xTurnPermission) {
  struct xTurnClient     *client;
  struct sockaddr_storage peer;
  xTimer                  timer;   /**< Repeating renewal timer.            */
  bool                    pending; /**< Waiting for a response.             */
  bool                    retried; /**< Answered one 438 since the renewal. */
};

/**
 * @brief TURN client instance.
 */
XDEF_STRUCT(xTurnClient) {
  xTurnConfig config;

  xTurnState  state;
  xStunTxnMgr txn_mgr; /**< Transaction manager.          */
  xEventLoop  loop;    /**< Event loop.                   */

  /* Allocation state */
  struct sockaddr_storage relayed_addr;
  struct sockaddr_storage mapped_addr;
  uint32_t                lifetime;      /**< Allocation lifetime (seconds).*/
  xTimer                  refresh_timer; /**< Refresh timer.                */

  /* Authentication */
  char realm[128];
  char nonce[256];
  bool has_credentials; /**< Got realm/nonce from 401.     */
  bool refresh_retried; /**< Answered one 438 since the refresh. */

  /* Permissions */
  xTurnPermission permissions[XTURN_MAX_PERMISSIONS];
  int             permission_count;
  uint32_t        permission_refresh_ms; /**< Interval for new permissions. */

  /* Channel bindings */
  xTurnChannel channels[XTURN_MAX_CHANNELS];
  int          channel_count;
  uint16_t     next_channel; /**< Next channel number to assign.*/
};

/**
 * @brief Initialize a TURN client.
 */
XCAPI(void) xTurnClientInit(xTurnClient *tc, const xTurnConfig *config);

/**
 * @brief Destroy a TURN client, releasing all resources.
 */
XCAPI(void) xTurnClientDestroy(xTurnClient *tc);

/**
 * @brief Start TURN allocation.
 */
XCAPI(xErrno) xTurnClientAllocate(xTurnClient *tc);

/**
 * @brief Create a permission for a peer address and keep it renewed.
 *
 * TURN permissions cover every port of an IP address. A repeated address
 * succeeds without another request.
 */
XCAPI(xErrno) xTurnClientCreatePermission(xTurnClient *tc, const struct sockaddr *peer);

/**
 * @brief Bind a channel to a peer address.
 *
 * @param tc    TURN client.
 * @param peer  Peer address.
 * @return      Channel number on success, -1 on failure.
 */
XCAPI(int) xTurnClientChannelBind(xTurnClient *tc, const struct sockaddr *peer);

/**
 * @brief Send data to a peer via TURN relay.
 *
 * Uses ChannelData if a channel is bound, otherwise Send Indication.
 */
XCAPI(xErrno) xTurnClientSendData(xTurnClient *tc, const struct sockaddr *peer, const uint8_t *data,
                                  size_t len);

/**
 * @brief Handle an incoming STUN message for the TURN client.
 *
 * @return true if the message was handled by the TURN client.
 */
XCAPI(bool) xTurnClientOnMessage(xTurnClient *tc, const xStunMsg *msg, const uint8_t *raw_buf,
                                 size_t raw_len, const struct sockaddr *from);

/**
 * @brief Handle incoming ChannelData.
 */
XCAPI(bool) xTurnClientOnChannelData(xTurnClient *tc, const uint8_t *buf, size_t len);

#endif /* XP2P_TURN_CLIENT_H */
