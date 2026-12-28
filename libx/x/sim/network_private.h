/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XSIM_NETWORK_PRIVATE_H
#define XSIM_NETWORK_PRIVATE_H

#include "simulation_private.h"
#include "socket.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>

#include <x/base/map.h>

typedef union {
  struct sockaddr     sa;
  struct sockaddr_in  v4;
  struct sockaddr_in6 v6;
} SimAddress;

typedef struct SimSocket SimSocket;
typedef struct SimRoute  SimRoute;

enum PacketKind {
  SimConnect,
  SimBytes,
  SimFin,
  SimDatagram
};

typedef struct {
  xList           link;
  SimSocket      *target;
  SimRoute       *route;
  SimAddress      source;
  enum PacketKind kind;
  uint64_t        at;
  uint64_t        serial;
  size_t          size;
  size_t          offset;
  unsigned char   data[];
} SimPacketData;

struct SimRoute {
  xSimNode  a, b;
  xSimLink  options;
  uint64_t  available[2]; /* serialization deadline for each direction */
  bool      delayed[2];
  SimRoute *next;
};

struct SimSocket {
  xList         link;
  xSimNode      node;
  int           fd;
  uint64_t      id;
  int           type;
  SimAddress    local, remote;
  int           error;
  int           ttl, nodelay, broadcast;
  struct linger linger;
  bool          bound;
  bool          listening;
  bool          connecting;
  bool          connected;
  bool          eof;
  bool          read_closed;
  bool          write_closed;
  size_t        backlog, queued;
  xList         incoming;        /* connections waiting for accept */
  xList         pending;         /* entry in listener's incoming queue */
  xList         input;           /* fully delivered packets */
  size_t        buffered;        /* unread and in-flight bytes */
  size_t        empty_datagrams; /* zero-length UDP messages still need a window slot */
  uint64_t      last_delivery;
  SimRoute     *route;
  SimSocket    *peer;
};

struct SimNetwork {
  xMap             descriptors;
  xList            sockets;
  xList            inflight;
  SimRoute        *routes;
  SimNetwork      *next;
  xSimNetworkStats stats;
  uint64_t         next_socket;
  uint64_t         next_packet;
};

static inline int sim_error(int code) {
  errno = code;
  return -1;
}

static inline uint16_t *sim_port(SimAddress *addr) {
  return addr->sa.sa_family == AF_INET ? &addr->v4.sin_port : &addr->v6.sin6_port;
}

static inline size_t sim_capacity(SimRoute *route) {
  return route->options.buffer_size ? route->options.buffer_size : 65536;
}

XCAPI_LOCAL(SimNetwork *) sim_network(xSim sim);
XCAPI_LOCAL(SimRoute *) sim_route(xSimNode a, xSimNode b);
XCAPI_LOCAL(SimSocket *) sim_open_socket(xSimNode node, int family, int type);
XCAPI_LOCAL(SimSocket *) sim_socket(int fd);
XCAPI_LOCAL(SimSocket *) sim_destination(xSimNode node, SimAddress *address, int type);
XCAPI_LOCAL(xSimNode) sim_host(xSimNode source, SimAddress *address);
XCAPI_LOCAL(bool) sim_match(const SimAddress *a, const SimAddress *b);
XCAPI_LOCAL(int)
sim_address(SimAddress *out, const struct sockaddr *address, socklen_t len, int family);
XCAPI_LOCAL(int) sim_copy_address(const SimAddress *address, struct sockaddr *dest, socklen_t *len);
XCAPI_LOCAL(int) sim_bind_source(SimSocket *socket, SimAddress *remote);
XCAPI_LOCAL(SimAddress) sim_source(SimSocket *socket, xSimNode target);
XCAPI_LOCAL(void) sim_dispose(SimSocket *socket, bool reset);
XCAPI_LOCAL(void) sim_discard(SimSocket *socket);
XCAPI_LOCAL(int)
sim_transmit(SimSocket *from, SimSocket *to, SimRoute *route, enum PacketKind kind,
             const void *bytes, size_t size);
XCAPI_LOCAL(ssize_t)
sim_receive(SimSocket *socket, void *data, size_t len, int flags, struct sockaddr *src,
            socklen_t *srclen);
XCAPI_LOCAL(void) sim_tcp_establish(SimSocket *client);
XCAPI_LOCAL(void) sim_tcp_reset(SimSocket *socket);
XCAPI_LOCAL(ssize_t) sim_tcp_send(SimSocket *socket, const void *data, size_t size);
XCAPI_LOCAL(ssize_t)
sim_udp_send(SimSocket *socket, const void *data, size_t size, SimAddress *dest);

#endif
