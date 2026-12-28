/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "network_private.h"

/* The fd API also permits an owner to query or drop a socket between
 * steps. Descriptors never collide with a later incarnation. Stable per-
 * world IDs, rather than this process-wide counter, go into decisions. */
static __thread SimNetwork *worlds;
static unsigned             last_fd = 0x3fffffffu;

SimNetwork *sim_network(xSim sim) {
  if (sim->owner != loop_thread_id()) return NULL;
  if (sim->net) return sim->net;
  SimNetwork *net = calloc(1, sizeof(*net));
  if (!net) return NULL;
  net->descriptors = xMapCreate(xMapType_Hash, 16, xMapIntHash, xMapIntEq);
  if (!net->descriptors) {
    free(net);
    return NULL;
  }
  xListInit(&net->sockets);
  xListInit(&net->inflight);
  net->next = worlds;
  worlds    = net;
  sim->net  = net;
  return net;
}

void sim_network_destroy(xSim sim) {
  SimNetwork *net = sim->net;
  if (!net) return;
  SimNetwork **p = &worlds;
  while (*p != net)
    p = &(*p)->next;
  *p = net->next;
  while (net->routes) {
    SimRoute *route = net->routes;
    net->routes     = route->next;
    free(route);
  }
  xMapDestroy(net->descriptors);
  free(net);
}

static void *key(int fd) {
  return (void *)(uintptr_t)fd;
}

SimSocket *sim_socket(int fd) {
  xSimNode owner = xSimCurrentNode();
  for (SimNetwork *net = worlds; net; net = net->next) {
    SimSocket *s = xMapGet(net->descriptors, key(fd));
    if (s && (!owner || s->node == owner)) return s;
  }
  errno = EBADF;
  return NULL;
}

SimSocket *sim_open_socket(xSimNode node, int family, int type) {
  SimNetwork *net = sim_network(node->sim);
  if (!net || !node->online) {
    errno = net ? ENETDOWN : ENOMEM;
    return NULL;
  }
  unsigned fd = xAtomicLoad(&last_fd, xAtomicRelaxed);
  do {
    if (fd >= INT_MAX) {
      errno = EMFILE;
      return NULL;
    }
  } while (!xAtomicCasWeak(&last_fd, &fd, fd + 1, xAtomicRelaxed));
  SimSocket *s = calloc(1, sizeof(*s));
  if (!s || xMapSet(net->descriptors, key((int)(fd + 1)), s)) {
    free(s);
    errno = ENOMEM;
    return NULL;
  }
  s->fd                 = (int)(fd + 1);
  s->id                 = ++net->next_socket;
  s->node               = node;
  s->local.sa.sa_family = family;
  s->type               = type;
  s->ttl                = 64;
  xListInit(&s->pending);
  xListInit(&s->incoming);
  xListInit(&s->input);
  xListAddHead(&net->sockets, &s->link);
  ++net->stats.sockets;
  return s;
}

int xSimSocket(int family, int type, int protocol) {
  xSimNode node = xSimCurrentNode();
  if (!node) return sim_error(EINVAL);
  if (family != AF_INET && family != AF_INET6) return sim_error(EAFNOSUPPORT);
  if (type != SOCK_STREAM && type != SOCK_DGRAM) return sim_error(EPROTOTYPE);
  if (protocol && protocol != (type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP))
    return sim_error(EPROTONOSUPPORT);
  SimSocket *socket = sim_open_socket(node, family, type);
  return socket ? socket->fd : -1;
}

static socklen_t length(int family) {
  return family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
}

int sim_address(SimAddress *out, const struct sockaddr *address, socklen_t len, int family) {
  if (!address || len < length(family)) return sim_error(EINVAL);
  if (address->sa_family != family) return sim_error(EAFNOSUPPORT);
  memset(out, 0, sizeof(*out));
  memcpy(out, address, length(family));
  return 0;
}

int sim_copy_address(const SimAddress *address, struct sockaddr *dest, socklen_t *len) {
  if (!dest || !len) return sim_error(EINVAL);
  socklen_t size = length(address->sa.sa_family);
  memcpy(dest, address, size < *len ? size : *len);
  *len = size;
  return 0;
}

static bool wildcard(const SimAddress *a) {
  return a->sa.sa_family == AF_INET ? a->v4.sin_addr.s_addr == INADDR_ANY
                                    : IN6_IS_ADDR_UNSPECIFIED(&a->v6.sin6_addr);
}

static bool same_ip(const SimAddress *a, const SimAddress *b) {
  if (a->sa.sa_family != b->sa.sa_family) return false;
  return a->sa.sa_family == AF_INET ? a->v4.sin_addr.s_addr == b->v4.sin_addr.s_addr
                                    : IN6_ARE_ADDR_EQUAL(&a->v6.sin6_addr, &b->v6.sin6_addr);
}

bool sim_match(const SimAddress *a, const SimAddress *b) {
  return same_ip(a, b) && (a->sa.sa_family == AF_INET ? a->v4.sin_port == b->v4.sin_port
                                                      : a->v6.sin6_port == b->v6.sin6_port);
}

xSimNode sim_host(xSimNode source, SimAddress *address) {
  if (wildcard(address)) return source;
  if (address->sa.sa_family == AF_INET6)
    return IN6_IS_ADDR_LOOPBACK(&address->v6.sin6_addr) ? source : NULL;
  uint32_t ip = ntohl(address->v4.sin_addr.s_addr);
  if ((ip >> 24) == 127) return source;
  size_t index = (ip & 0xffffffu) - 1u;
  return (ip >> 24) == 10 && index < source->sim->count ? source->sim->nodes[index] : NULL;
}

SimSocket *sim_destination(xSimNode node, SimAddress *address, int type) {
  if (!node || !node->online) return NULL;
  xList *it;
  xListForEach(it, &node->sim->net->sockets) {
    SimSocket *s = xContainerOf(it, SimSocket, link);
    if (s->node == node && s->bound && s->type == type &&
        s->local.sa.sa_family == address->sa.sa_family &&
        *sim_port(&s->local) == *sim_port(address) &&
        (wildcard(&s->local) || wildcard(address) || same_ip(&s->local, address)))
      return s;
  }
  return NULL;
}

static int bind_address(SimSocket *socket, SimAddress address) {
  if (socket->bound) return sim_error(EINVAL);
  if (sim_host(socket->node, &address) != socket->node) return sim_error(EADDRNOTAVAIL);
  if (*sim_port(&address)) {
    if (sim_destination(socket->node, &address, socket->type)) return sim_error(EADDRINUSE);
  } else {
    unsigned attempts = 16384;
    do {
      if (!attempts--) return sim_error(EADDRINUSE);
      *sim_port(&address) = htons((uint16_t)(49152 + socket->node->next_port++ % 16384));
    } while (sim_destination(socket->node, &address, socket->type));
  }
  socket->local = address;
  socket->bound = true;
  return 0;
}

int xSimBind(int fd, const struct sockaddr *address, socklen_t len) {
  SimSocket *s = sim_socket(fd);
  SimAddress local;
  if (!s || sim_address(&local, address, len, s->local.sa.sa_family)) return -1;
  return bind_address(s, local);
}

SimAddress sim_source(SimSocket *socket, xSimNode target) {
  SimAddress local = socket->local;
  if (!wildcard(&local)) return local;
  if (local.sa.sa_family == AF_INET6)
    local.v6.sin6_addr = in6addr_loopback;
  else if (socket->node == target)
    local.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  else
    local.v4.sin_addr.s_addr = htonl(0x0a000000u | socket->node->id);
  return local;
}

int sim_bind_source(SimSocket *socket, SimAddress *remote) {
  if (!socket->bound && bind_address(socket, socket->local)) return -1;
  if (socket->type == SOCK_STREAM)
    socket->local = sim_source(socket, sim_host(socket->node, remote));
  return 0;
}

int xSimGetSockName(int fd, struct sockaddr *addr, socklen_t *len) {
  SimSocket *s = sim_socket(fd);
  return s ? sim_copy_address(&s->local, addr, len) : -1;
}

int xSimGetPeerName(int fd, struct sockaddr *addr, socklen_t *len) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (!s->connected) return sim_error(ENOTCONN);
  return sim_copy_address(&s->remote, addr, len);
}

static void *option_value(SimSocket *s, int level, int option, socklen_t *len) {
  *len = sizeof(int);
  if (level == IPPROTO_TCP && option == TCP_NODELAY) return &s->nodelay;
  if (level == IPPROTO_IP && option == IP_TTL) return &s->ttl;
  if (level != SOL_SOCKET) return NULL;
  switch (option) {
  case SO_ERROR:
    return &s->error;
  case SO_TYPE:
    return &s->type;
  case SO_BROADCAST:
    return &s->broadcast;
  case SO_LINGER:
    *len = sizeof(s->linger);
    return &s->linger;
  default:
    return NULL;
  }
}

int xSimGetSockOpt(int fd, int level, int option, void *value, socklen_t *len) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  socklen_t size;
  void     *source = option_value(s, level, option, &size);
  if (!source) return sim_error(ENOPROTOOPT);
  if (!value || !len) return sim_error(EINVAL);
  if (*len > size) *len = size;
  memcpy(value, source, *len);
  if (source == &s->error) s->error = 0;
  return 0;
}

int xSimSetSockOpt(int fd, int level, int option, const void *value, socklen_t len) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (!value) return sim_error(EINVAL);
  if (level == SOL_SOCKET && option == SO_REUSEADDR) return 0;
#ifdef SO_REUSEPORT
  if (level == SOL_SOCKET && option == SO_REUSEPORT) return 0;
#endif
  socklen_t size;
  void     *dest = option_value(s, level, option, &size);
  if (!dest || dest == &s->error || dest == &s->type) return sim_error(ENOPROTOOPT);
  if (len < size) return sim_error(EINVAL);
  memcpy(dest, value, size);
  return 0;
}

xEventMask sim_socket_ready(xSimNode node, int fd, uint64_t *subject) {
  SimNetwork *net = node->sim->net;
  SimSocket  *s   = net ? xMapGet(net->descriptors, key(fd)) : NULL;
  if (!s || s->node != node) return 0;
  *subject = s->id;
  if (s->listening) return xListEmpty(&s->incoming) ? 0 : xEvent_Read;
  if (s->error) return xEvent_Read | xEvent_Write;
  xEventMask mask = 0;
  if (!xListEmpty(&s->input) || s->eof || s->read_closed) mask |= xEvent_Read;
  if (s->type == SOCK_DGRAM ||
      (s->connected && (!s->peer || s->write_closed || s->peer->read_closed ||
                        s->peer->buffered < sim_capacity(s->route))))
    mask |= xEvent_Write;
  return mask;
}

void sim_dispose(SimSocket *s, bool reset) {
  SimNetwork *net = s->node->sim->net;
  while (!xListEmpty(&s->incoming)) {
    SimSocket *child = xContainerOf(s->incoming.next, SimSocket, pending);
    xListDel(&child->pending);
    sim_dispose(child, true);
  }
  if (s->peer) {
    if (reset || (s->linger.l_onoff && !s->linger.l_linger) ||
        (!s->write_closed && sim_transmit(s, s->peer, s->route, SimFin, NULL, 0)))
      sim_tcp_reset(s->peer);
    if (s->peer) s->peer->peer = NULL;
  }
  sim_discard(s);
  xListDel(&s->link);
  xMapDel(net->descriptors, key(s->fd));
  --net->stats.sockets;
  free(s);
}

int xSimClose(int fd) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  sim_dispose(s, false);
  return 0;
}

ssize_t xSimRecvFrom(int fd, void *buf, size_t len, int flags, struct sockaddr *src,
                     socklen_t *srclen) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (len && !buf) return sim_error(EFAULT);
  return sim_receive(s, buf, len, flags, src, srclen);
}

ssize_t xSimRecv(int fd, void *buf, size_t len, int flags) {
  return xSimRecvFrom(fd, buf, len, flags, NULL, NULL);
}

ssize_t xSimSend(int fd, const void *buf, size_t len, int flags) {
  return xSimSendTo(fd, buf, len, flags, NULL, 0);
}

ssize_t xSimSendTo(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
                   socklen_t destlen) {
  (void)flags;
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (len && !buf) return sim_error(EFAULT);
  if (s->type == SOCK_STREAM) return sim_tcp_send(s, buf, len);
  SimAddress address = s->remote;
  if (dest && sim_address(&address, dest, destlen, s->local.sa.sa_family)) return -1;
  if (!dest && !s->connected) return sim_error(EDESTADDRREQ);
  return sim_udp_send(s, buf, len, &address);
}
