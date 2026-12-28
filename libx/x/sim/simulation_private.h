/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XSIM_SIMULATION_PRIVATE_H
#define XSIM_SIMULATION_PRIVATE_H

#include <x/base/event_private.h>
#include <x/sim/network.h>

typedef struct SimLoop    SimLoop;
typedef struct SimNetwork SimNetwork;

enum SimWork {
  SimPost,
  SimTask,
  SimTimer,
  SimIo,
  SimExit,
  SimPacket
};

/* The tag is part of the portable replay contract. */
enum SimDecision {
  SimNodeAdded     = 1,
  SimCrash         = 2,
  SimRestart       = 3,
  SimDispatch      = 4,
  SimSteal         = 5,
  SimLookup        = 6,
  SimDnsDelay      = 7,
  SimDnsFailure    = 8,
  SimConfigureLink = 9,
  SimReset         = 10
};

/* Every decision names a stable node/worker and a dispatch source. The
 * native scheduler still chooses and owns the runnable within its queue. */
struct SimLoop {
  struct xEventLoop_ base;
  xSimNode           node;
  uint64_t           id;
  uint64_t           ready_since[SimPacket];
  size_t             cursor;
  bool               exiting;
};

struct xSimNode_ {
  xSim      sim;
  uint32_t  id;
  unsigned  next_port;
  char      ip[16];
  char     *name;
  size_t    count;
  SimLoop **loops;
  bool      online;
  xErrno    dns_error;
};

typedef struct {
  SimLoop     *loop;
  enum SimWork kind;
  uint64_t     order;
  uint64_t     subject;
} SimChoice;

struct xSim_ {
  xTestClock  clock;
  xSimJournal journal;
  xSimNode   *nodes;
  size_t      count;
  SimChoice  *choices;
  size_t      capacity;
  uint64_t    sequence;
  uint64_t    steps;
  uint64_t    limit;
  xSimPolicy  policy;
  uint64_t    switches;
  uint64_t    previous;
  uint64_t    packet_order;
  uint64_t    packet_subject;
  uintptr_t   owner;
  bool        driving;
  bool        destroying;
  xErrno      error;
  const char *message;
  uint64_t    dns_delay;
  SimNetwork *net;
};

static inline uint64_t sim_mix(uint64_t hash, uint64_t value) {
  return (hash ^ value) * UINT64_C(1099511628211);
}

XCAPI_LOCAL(void) sim_fail(xSim sim, xErrno error, const char *message);
XCAPI_LOCAL(void) sim_observe(xSim sim, uint64_t tag, uint64_t fingerprint);
XCAPI_LOCAL(SimLoop *) sim_create_loop(xSimNode node, uint64_t id);
XCAPI_LOCAL(bool) sim_dispatch(SimLoop *loop, enum SimWork kind);
XCAPI_LOCAL(uint64_t) sim_task_state(struct xEventLoop_ *loop);
XCAPI_LOCAL(size_t) sim_shared_tasks(xSchedulerWorker worker);
XCAPI_LOCAL(bool) sim_io_ready(SimLoop *loop, uint64_t *subject);
XCAPI_LOCAL(xEventMask) sim_socket_ready(xSimNode node, int fd, uint64_t *subject);
XCAPI_LOCAL(bool) sim_next_packet(xSim sim, uint64_t *at, uint64_t *subject);
XCAPI_LOCAL(void) sim_deliver_packet(xSim sim);
XCAPI_LOCAL(void) sim_network_crash(xSimNode node);
XCAPI_LOCAL(void) sim_network_destroy(xSim sim);

#endif
