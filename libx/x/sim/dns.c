/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "simulation_private.h"

#include <arpa/inet.h>
#include <strings.h>

static xSimNode by_name(xSim sim, const char *name) {
  for (size_t i = 0; i < sim->count; ++i)
    if (!strcasecmp(sim->nodes[i]->name, name)) return sim->nodes[i];
  return NULL;
}

xErrno xSimResolve(const char *name, int family, struct sockaddr_storage *address,
                   socklen_t *length, uint64_t *delay_ms) {
  xSim sim = xSimCurrent();
  if (!sim) return xErrno_InvalidContext;
  if (!name || !address || !length || !delay_ms) return xErrno_InvalidArg;
  *delay_ms = sim->dns_delay;
  *length   = 0;
  memset(address, 0, sizeof(*address));
  uint64_t hash = sim_mix(xSimWorkerId(), family);
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
    hash = sim_mix(hash, *p);
  sim_observe(sim, SimLookup, hash);
  struct sockaddr_in  *v4      = (struct sockaddr_in *)address;
  struct sockaddr_in6 *v6      = (struct sockaddr_in6 *)address;
  const char          *literal = name;
  if (!strcasecmp(name, "localhost")) {
    literal = family == AF_INET6 ? "::1" : "127.0.0.1";
  } else {
    xSimNode node = by_name(sim, name);
    if (node) {
      if (node->dns_error) return node->dns_error;
      literal = node->ip;
    }
  }
  if (family != AF_INET6 && inet_pton(AF_INET, literal, &v4->sin_addr) == 1) {
    v4->sin_family = AF_INET;
    *length        = sizeof(*v4);
    return xErrno_Ok;
  }
  if (family != AF_INET && inet_pton(AF_INET6, literal, &v6->sin6_addr) == 1) {
    v6->sin6_family = AF_INET6;
    *length         = sizeof(*v6);
    return xErrno_Ok;
  }
  return xErrno_DnsNotFound;
}

void xSimDnsDelay(xSim sim, uint64_t ms) {
  if (!sim || sim->owner != loop_thread_id()) return;
  sim_observe(sim, SimDnsDelay, ms);
  if (!xSimStatus(sim)) sim->dns_delay = ms;
}

xErrno xSimDnsFail(xSim sim, const char *name, xErrno error) {
  if (!sim || !name) return xErrno_InvalidArg;
  if (sim->owner != loop_thread_id()) return xErrno_InvalidContext;
  xSimNode node = by_name(sim, name);
  if (!node) return xErrno_NotFound;
  sim_observe(sim, SimDnsFailure, sim_mix(node->id, error));
  if (!xSimStatus(sim)) node->dns_error = error;
  return xSimStatus(sim);
}
