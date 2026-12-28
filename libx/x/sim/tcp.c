/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "network_private.h"

int xSimListen(int fd, int backlog) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (s->type != SOCK_STREAM || !s->bound || s->connected || s->connecting)
    return sim_error(EINVAL);
  s->listening = true;
  s->backlog   = backlog > 0 ? (size_t)backlog : 1;
  return 0;
}

int xSimConnect(int fd, const struct sockaddr *addr, socklen_t len) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (s->connecting) return sim_error(EALREADY);
  if (s->connected && s->type == SOCK_STREAM) return sim_error(EISCONN);
  if (s->listening) return sim_error(EINVAL);
  SimAddress remote;
  if (sim_address(&remote, addr, len, s->local.sa.sa_family)) return -1;
  xSimNode target = sim_host(s->node, &remote);
  if (!target) return sim_error(ENETUNREACH);
  if (sim_bind_source(s, &remote)) return -1;
  s->remote = remote;
  if (s->type == SOCK_DGRAM) {
    s->connected = true;
    return 0;
  }
  s->route = sim_route(s->node, target);
  if (!s->route) return sim_error(ENOMEM);
  if (sim_transmit(s, s, s->route, SimConnect, NULL, 0)) return -1;
  s->connecting = true;
  return sim_error(EINPROGRESS);
}

/* A connection joins the backlog only on delivery. Closing an unfinished
 * client removes the pending connect before it can reach the listener. */
void sim_tcp_establish(SimSocket *client) {
  xSimNode   node     = sim_host(client->node, &client->remote);
  SimSocket *listener = sim_destination(node, &client->remote, SOCK_STREAM);
  client->connecting  = false;
  if (!listener || !listener->listening || listener->queued >= listener->backlog) {
    client->error = ECONNREFUSED;
    return;
  }
  SimSocket *server = sim_open_socket(node, client->local.sa.sa_family, SOCK_STREAM);
  if (!server) {
    client->error = ENOMEM;
    return;
  }
  server->local     = client->remote;
  server->remote    = client->local;
  server->route     = client->route;
  client->peer      = server;
  server->peer      = client;
  client->connected = server->connected = true;
  xListAddTail(&listener->incoming, &server->pending);
  ++listener->queued;
}

int xSimAccept(int fd, struct sockaddr *addr, socklen_t *len) {
  SimSocket *listener = sim_socket(fd);
  if (!listener) return -1;
  if (!listener->listening) return sim_error(EINVAL);
  if (xListEmpty(&listener->incoming)) return sim_error(EAGAIN);
  SimSocket *s = xContainerOf(listener->incoming.next, SimSocket, pending);
  if (addr && sim_copy_address(&s->remote, addr, len)) return -1;
  xListDel(&s->pending);
  xListInit(&s->pending);
  --listener->queued;
  if (s->error) {
    sim_dispose(s, true);
    return sim_error(ECONNABORTED);
  }
  return s->fd;
}

void sim_tcp_reset(SimSocket *s) {
  sim_discard(s);
  s->connecting = false;
  s->error      = ECONNRESET;
  s->eof        = true;
  if (s->peer) {
    s->peer->peer = NULL;
    s->peer       = NULL;
  }
}

ssize_t sim_tcp_send(SimSocket *s, const void *data, size_t size) {
  if (s->error) return sim_error(s->error);
  if (!s->connected) return sim_error(ENOTCONN);
  if (s->write_closed || !s->peer || s->peer->read_closed) return sim_error(EPIPE);
  if (!size) return 0;
  size_t capacity = sim_capacity(s->route);
  if (s->peer->buffered >= capacity) return sim_error(EAGAIN);
  size_t space = capacity - s->peer->buffered;
  if (size > space) size = space;
  if (size > 65536) size = 65536;
  if (sim_transmit(s, s->peer, s->route, SimBytes, data, size)) return -1;
  return (ssize_t)size;
}

ssize_t xSimWritev(int fd, const struct iovec *iov, int count) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (count < 0 || (!iov && count)) return sim_error(EINVAL);
  if (s->type != SOCK_STREAM) return sim_error(EOPNOTSUPP);
  ssize_t sent = 0;
  for (int i = 0; i < count; ++i) {
    if (!iov[i].iov_len) continue;
    if (!iov[i].iov_base) return sent ? sent : sim_error(EFAULT);
    ssize_t n = sim_tcp_send(s, iov[i].iov_base, iov[i].iov_len);
    if (n < 0) return sent ? sent : n;
    sent += n;
    if ((size_t)n < iov[i].iov_len) break;
  }
  return sent;
}

int xSimShutdown(int fd, int how) {
  SimSocket *s = sim_socket(fd);
  if (!s) return -1;
  if (!s->connected) return sim_error(ENOTCONN);
  if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return sim_error(EINVAL);
  if (how != SHUT_RD && !s->write_closed) {
    if (s->peer && sim_transmit(s, s->peer, s->route, SimFin, NULL, 0)) return -1;
    s->write_closed = true;
  }
  if (how != SHUT_WR) {
    s->read_closed = true;
    sim_discard(s);
  }
  return 0;
}
