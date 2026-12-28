/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "network_private.h"

ssize_t sim_udp_send(SimSocket *s, const void *data, size_t size, SimAddress *dest) {
  if (size > 65507) return sim_error(EMSGSIZE);
  if (s->write_closed) return sim_error(EPIPE);
  if (sim_bind_source(s, dest)) return -1;
  xSimNode   node     = sim_host(s->node, dest);
  SimSocket *receiver = sim_destination(node, dest, SOCK_DGRAM);
  SimAddress source   = sim_source(s, node);
  if (!receiver || receiver->read_closed ||
      (receiver->connected && !sim_match(&receiver->remote, &source))) {
    ++s->node->sim->net->stats.dropped;
    return (ssize_t)size;
  }
  SimRoute *route = sim_route(s->node, node);
  if (!route) return sim_error(ENOMEM);
  if (sim_transmit(s, receiver, route, SimDatagram, data, size)) return -1;
  return (ssize_t)size;
}
