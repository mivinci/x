/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_DISCOVERY_PRIVATE_H
#define XBT_DISCOVERY_PRIVATE_H

#include "session_private.h"

typedef struct {
  xBtPeer   peer;
  uint32_t  sources;
  uint32_t  failures;
  uint64_t  due;
  xBtConnId via;
  xBtConnId conn;
} BtCandidate;

typedef enum {
  BT_HTTP,
  BT_UDP,
  BT_WEBSOCKET
} BtScheme;

typedef struct {
  char      *url;
  uint32_t   tier;
  BtScheme   scheme;
  xBtAddress address;
  uint64_t   connection;
  uint64_t   expires;
  uint64_t   due[2];
  bool       started[2];
  bool       completed[2];
} BtTracker;

typedef struct {
  char    *name;
  uint16_t port;
  xBtJobId pending;
  uint64_t due;
} BtHost;

struct BtDiscovery {
  BtCandidate *peers;
  uint32_t     count;
  uint32_t     cursor;
  BtHost       hosts[BT_MAGNET_MAX_ITEMS];
  size_t       host_count;
  BtTracker    trackers[BT_TRACKERS];
  size_t       tracker_count;
  size_t       current;
  uint32_t     failures;
  uint32_t     key;
  uint64_t     retry;
  xBtJobId     pending;
  xBtAnnounce  announce;
  uint32_t     identity;
  uint32_t     transaction;
  uint32_t     attempt;
  uint64_t     response_due;
  bool         udp_connect;
  bool         waiting_to_send;
  bool         stopping;
};

XCAPI_LOCAL(bool) btSplitHost(const char *text, char host[256], uint16_t *port);
XCAPI_LOCAL(bool) btNumeric(const char *text, uint16_t port, xBtAddress *address);
XCAPI_LOCAL(BtWork *) btResolve(BtTorrent *t, const char *host, uint16_t port);
XCAPI_LOCAL(BtWork *) btTrackerJob(BtTorrent *t, uint32_t ready);
XCAPI_LOCAL(void) btTrackerDone(BtTorrent *t, BtWork *job, const xBtJobResult *result);
XCAPI_LOCAL(void) btTrackerTimer(BtTorrent *t, uint64_t *deadline, bool expire);
XCAPI_LOCAL(void) btDropPackets(BtTorrent *t, xBtEndpoint endpoint);

#endif // XBT_DISCOVERY_PRIVATE_H
