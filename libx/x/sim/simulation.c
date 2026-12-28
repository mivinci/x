/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "simulation_private.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <strings.h>

#include <x/base/memory.h>

static xSim create(xSimJournal journal) {
  if (!journal) return NULL;
  static xVTable clock_vtable = {0};
  xSim           sim          = calloc(1, sizeof(*sim));
  if (sim) {
    sim->clock = xAlloc("xTestClock", sizeof(struct xTestClock_), 1, &clock_vtable);
    if (sim->clock) {
      struct xTestClock_ *clock = sim->clock;
      clock->now_ns             = 0;
      clock->simulated          = true;
      clock->wake_order         = 0;
      sim->journal              = journal;
      sim->owner                = loop_thread_id();
      sim->limit                = 1000000;
      sim->switches             = UINT64_MAX;
      return sim;
    }
    free(sim);
  }
  xSimJournalDestroy(journal);
  return NULL;
}

xSim xSimCreate(uint64_t seed) {
  return create(xSimJournalCreate(seed));
}

xErrno xSimReplay(const char *path, xSim *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  xSimJournal journal;
  xErrno      err = xSimJournalLoad(path, &journal);
  if (err) return err;
  *out = create(journal);
  return *out ? xErrno_Ok : xErrno_NoMemory;
}

xSimJournal xSimDecisions(xSim sim) {
  return sim ? sim->journal : NULL;
}

xTestClock xSimClock(xSim sim) {
  return sim ? sim->clock : NULL;
}

uint64_t xSimNowNs(xSim sim) {
  return sim ? xTestClockNowNs(sim->clock) : 0;
}

uint64_t xSimSteps(xSim sim) {
  return sim ? sim->steps : 0;
}

void xSimNoteWake(xTestClock handle, uint64_t first_poll, bool aborting) {
  struct xTestClock_ *clock = handle;
  if (!clock || !clock->simulated || !first_poll) return;
  /* One task starts per step. Its first poll identifies the waker even if
   * another task was waiting on the same queue. No address or trace ID
   * enters the journal, and no separate decision is needed per wake. */
  uint64_t old = xAtomicLoad(&clock->wake_order, xAtomicRelaxed);
  uint64_t next;
  do {
    next = sim_mix(sim_mix(old, first_poll), aborting);
  } while (!xAtomicCasWeak(&clock->wake_order, &old, next, xAtomicRelaxed));
}

bool xSimCanDrive(xSim sim) {
  return sim && sim->owner == loop_thread_id() && !sim->driving && !sim->destroying;
}

/* The world owner is the sole consumer. Inspect published entries without
 * removing them or calling a user-supplied scheduler readiness hook. */
static size_t queued(xMpsc **head) {
  size_t count = 0;
  for (xMpsc *it = xAtomicLoad(head, xAtomicAcquire); it;
       it        = xAtomicLoad(&it->next, xAtomicAcquire))
    ++count;
  return count;
}

xSimStats xSimGetStats(xSim sim) {
  xSimStats stats = {0};
  if (!sim || sim->owner != loop_thread_id()) return stats;
  for (size_t n = 0; n < sim->count; ++n) {
    xSimNode node = sim->nodes[n];
    if (!node->online) continue;
    ++stats.online_nodes;
    for (size_t i = 0; i < node->count; ++i) {
      if (!node->loops[i]) continue;
      ++stats.workers;
      struct xEventLoop_ *loop = &node->loops[i]->base;
      stats.timers += xHeapSize(loop->timer_heap);
      xList *it;
      xListForEach(it, &loop->ready_timers) {
        ++stats.timers;
      }
      stats.posts += queued(&loop->done_head);
      stats.pinned_ready += queued(&loop->pinned.head);
      stats.shared_tasks += sim_shared_tasks(loop->worker);
    }
  }
  return stats;
}

void sim_fail(xSim sim, xErrno error, const char *message) {
  if (sim && !xSimStatus(sim)) {
    sim->error   = error;
    sim->message = message;
  }
}

xErrno xSimStatus(xSim sim) {
  if (!sim) return xErrno_InvalidArg;
  return sim->error ? sim->error : xSimJournalStatus(sim->journal);
}

const char *xSimMessage(xSim sim) {
  if (!sim) return "missing simulation";
  return sim->error ? sim->message : xSimJournalMessage(sim->journal);
}

xErrno xSimFinish(xSim sim) {
  xErrno err = xSimStatus(sim);
  return err ? err : xSimJournalFinish(sim->journal);
}

void sim_observe(xSim sim, uint64_t tag, uint64_t fingerprint) {
  if (!sim->destroying)
    xSimJournalChoose(sim->journal, xSimDomain_Scheduler, xSimNowNs(sim), tag, fingerprint, 1);
}

uint64_t xSimChoose(xSim sim, xSimDomain domain, uint64_t tag, uint64_t bound) {
  if (!sim || sim->destroying) return 0;
  xSimNode here   = xSimCurrentNode();
  uint64_t worker = here && here->sim == sim ? xSimWorkerId() : 0;
  return xSimJournalChoose(sim->journal, domain, xSimNowNs(sim), tag, worker, bound);
}

xErrno xSimConfigure(xSim sim, xSimPolicy policy, uint64_t switches, uint64_t limit) {
  if (!sim || policy < xSimPolicy_Random || policy > xSimPolicy_Bounded || !limit)
    return xErrno_InvalidArg;
  if (!xSimCanDrive(sim)) return xErrno_InvalidContext;
  if (sim->steps) return xErrno_InvalidState;
  sim->policy   = policy;
  sim->switches = policy == xSimPolicy_Bounded ? switches : UINT64_MAX;
  sim->limit    = limit;
  return xErrno_Ok;
}

static void retire(xSimNode node) {
  node->online = false;
  sim_network_crash(node);
  for (size_t i = 0; i < node->count; ++i) {
    xEventLoopDestroy(node->loops[i]);
    node->loops[i] = NULL;
  }
}

static void release_node(xSimNode node) {
  free(node->loops);
  free(node->name);
  free(node);
}

void xSimDestroy(xSim sim) {
  if (!xSimCanDrive(sim)) return;
  sim->destroying = true;
  for (size_t i = 0; i < sim->count; ++i)
    if (sim->nodes[i]->online) retire(sim->nodes[i]);
  sim_network_destroy(sim);
  for (size_t i = 0; i < sim->count; ++i)
    release_node(sim->nodes[i]);
  free(sim->nodes);
  free(sim->choices);
  xRelease(sim->clock);
  xSimJournalDestroy(sim->journal);
  free(sim);
}

static xErrno start(xSimNode node) {
  node->next_port = 0;
  for (size_t i = 0; i < node->count; ++i) {
    uint64_t id    = ((uint64_t)node->id << 32) | (i + 1);
    node->loops[i] = sim_create_loop(node, id);
    if (!node->loops[i]) {
      retire(node);
      return xErrno_NoMemory;
    }
  }
  node->online = true;
  return xErrno_Ok;
}

xSimNode xSimAddNode(xSim sim, const char *name, size_t workers) {
  if (!xSimCanDrive(sim) || !name || !*name || !workers || workers > UINT32_MAX ||
      sim->count >= 0xffffff || workers > (SIZE_MAX / sizeof(SimChoice) - sim->capacity - 1) / 4)
    return NULL;
  struct in6_addr address;
  if (!strcasecmp(name, "localhost") || inet_pton(AF_INET, name, &address) == 1 ||
      inet_pton(AF_INET6, name, &address) == 1)
    return NULL;
  for (size_t i = 0; i < sim->count; ++i)
    if (!strcasecmp(sim->nodes[i]->name, name)) return NULL;
  xSimNode node = calloc(1, sizeof(*node));
  if (!node) goto fail;
  node->sim   = sim;
  node->count = workers;
  node->id    = (uint32_t)sim->count + 1;
  snprintf(node->ip, sizeof(node->ip), "10.%u.%u.%u", node->id >> 16, (node->id >> 8) & 255,
           node->id & 255);
  node->name  = malloc(strlen(name) + 1);
  node->loops = calloc(workers, sizeof(*node->loops));
  if (!node->name || !node->loops) goto fail;
  strcpy(node->name, name);
  xSimNode *nodes = realloc(sim->nodes, (sim->count + 1) * sizeof(*nodes));
  if (!nodes) goto fail;
  sim->nodes          = nodes;
  size_t     capacity = sim->capacity + workers * 4;
  SimChoice *choices  = realloc(sim->choices, (capacity + 1) * sizeof(*choices));
  if (!choices) goto fail;
  sim->choices  = choices;
  uint64_t hash = sim_mix(workers, node->id);
  for (const unsigned char *s = (const unsigned char *)name; *s; ++s)
    hash = sim_mix(hash, *s);
  sim_observe(sim, SimNodeAdded, hash);
  /* Keep topology construction usable after a replay mismatch. The
   * driver reports the first mismatch before executing another step. */
  if (start(node)) goto fail;
  sim->capacity            = capacity;
  sim->nodes[sim->count++] = node;
  return node;

fail:
  if (node) release_node(node);
  sim_fail(sim, xErrno_NoMemory, "cannot allocate simulation node");
  return NULL;
}

xEventLoop xSimNodeLoop(xSimNode node, size_t worker) {
  return node && node->online && worker < node->count ? node->loops[worker] : NULL;
}

const char *xSimNodeIp(xSimNode node) {
  return node ? node->ip : NULL;
}

uint32_t xSimNodeId(xSimNode node) {
  return node ? node->id : 0;
}

xErrno xSimNodeCrash(xSimNode node) {
  if (!node) return xErrno_InvalidArg;
  xSim sim = node->sim;
  if (!xSimCanDrive(sim)) return xErrno_InvalidContext;
  if (!node->online) return xErrno_InvalidState;
  sim_observe(sim, SimCrash, node->id);
  sim->driving = true;
  retire(node);
  sim->driving = false;
  return xSimStatus(sim);
}

xErrno xSimNodeRestart(xSimNode node) {
  if (!node) return xErrno_InvalidArg;
  xSim sim = node->sim;
  if (!xSimCanDrive(sim)) return xErrno_InvalidContext;
  if (node->online) return xErrno_InvalidState;
  sim_observe(sim, SimRestart, node->id);
  xErrno err = xSimStatus(sim);
  return err ? err : start(node);
}

static void offer(xSim sim, size_t *count, SimLoop *worker, enum SimWork kind, uint64_t subject) {
  uint64_t *order = &worker->ready_since[kind];
  if (!*order) *order = ++sim->sequence;
  sim->choices[(*count)++] = (SimChoice){worker, kind, *order, subject};
}

/* A saturated timer at UINT64_MAX remains distinguishable from an empty
 * heap. Only global quiescence permits advancing the world's one clock. */
struct Horizon {
  uint64_t at;
  bool     pending;
};

static void consider(struct Horizon *next, uint64_t at) {
  if (!next->pending || at < next->at) next->at = at;
  next->pending = true;
}

static size_t collect(xSim sim, uint64_t now, struct Horizon *next) {
  size_t count = 0;
  for (size_t n = 0; n < sim->count; ++n) {
    xSimNode node = sim->nodes[n];
    if (!node->online) continue;
    for (size_t i = 0; i < node->count; ++i) {
      SimLoop *worker = node->loops[i];
      if (!worker) continue;
      /* Exit replaces every other source. A native worker returning from
       * its driver also retires queued work instead of polling it again. */
      if (xAtomicLoad(&worker->exiting, xAtomicAcquire)) {
        offer(sim, &count, worker, SimExit, 0);
        continue;
      }
      struct xEventLoop_ *loop = &worker->base;
      if (!xMpscEmpty(&loop->done_head))
        offer(sim, &count, worker, SimPost, xAtomicLoad(&loop->post_sequence, xAtomicRelaxed));
      /* A scheduler only advertises work to the current owning worker. */
      xEventLoopEnter(loop);
      bool ready = loop_has_ready_tasks(loop);
      xEventLoopLeave();
      if (ready)
        offer(sim, &count, worker, SimTask, sim_task_state(loop));
      else
        worker->ready_since[SimTask] = 0;
      struct xTimer_ *timer = xListEmpty(&loop->ready_timers)
                                ? xHeapPeek(loop->timer_heap)
                                : xContainerOf(loop->ready_timers.next, struct xTimer_, ready_node);
      if (timer && timer->deadline_ns <= now)
        offer(sim, &count, worker, SimTimer, timer->ordinal);
      else {
        worker->ready_since[SimTimer] = 0;
        if (timer) consider(next, timer->deadline_ns);
      }
      uint64_t subject;
      if (sim_io_ready(worker, &subject))
        offer(sim, &count, worker, SimIo, subject);
      else
        worker->ready_since[SimIo] = 0;
    }
  }
  uint64_t at, subject;
  if (!sim_next_packet(sim, &at, &subject)) {
    sim->packet_order = 0;
  } else if (at > now) {
    consider(next, at);
    sim->packet_order = 0;
  } else {
    /* Preserve readiness across scans while other workers are busy. */
    if (!sim->packet_order || subject != sim->packet_subject) {
      sim->packet_order   = ++sim->sequence;
      sim->packet_subject = subject;
    }
    sim->choices[count++] = (SimChoice){NULL, SimPacket, sim->packet_order, subject};
  }
  return count;
}

static uint64_t identity(const SimChoice *choice) {
  return choice->loop ? choice->loop->id : UINT64_MAX;
}

static SimChoice *choose(xSim sim, size_t count) {
  uint64_t            hash  = sim_mix(sim_mix(sim->policy, sim->switches), sim->limit);
  struct xTestClock_ *clock = sim->clock;
  hash                      = sim_mix(hash, xAtomicLoad(&clock->wake_order, xAtomicRelaxed));
  size_t oldest = 0, peer = count, previous = count;
  for (size_t i = 0; i < count; ++i) {
    SimChoice *item = &sim->choices[i];
    uint64_t   id   = identity(item);
    hash            = sim_mix(sim_mix(sim_mix(hash, id), item->kind), item->subject);
    if (item->order < sim->choices[oldest].order) oldest = i;
    if (id == sim->previous && (previous == count || item->order < sim->choices[previous].order))
      previous = i;
    if (id > sim->previous && peer == count) peer = i;
  }
  size_t index;
  if (sim->policy == xSimPolicy_Fifo) {
    index = oldest;
  } else if (sim->policy == xSimPolicy_RoundRobin) {
    index = peer == count ? 0 : peer;
    for (size_t i = index + 1;
         i < count && identity(&sim->choices[i]) == identity(&sim->choices[index]); ++i)
      if (sim->choices[i].order < sim->choices[index].order) index = i;
  } else if (sim->policy == xSimPolicy_Bounded && !sim->switches && previous != count) {
    index = previous;
  } else {
    index = xSimJournalChoose(sim->journal, xSimDomain_Scheduler, xSimNowNs(sim), SimDispatch, hash,
                              count);
    if (sim->policy == xSimPolicy_Bounded && previous != count &&
        identity(&sim->choices[index]) != sim->previous)
      --sim->switches;
    sim->previous = identity(&sim->choices[index]);
    return &sim->choices[index];
  }
  sim_observe(sim, SimDispatch, sim_mix(hash, index));
  sim->previous = identity(&sim->choices[index]);
  return &sim->choices[index];
}

bool xSimStep(xSim sim, uint64_t target_ns) {
  if (!sim || xSimStatus(sim) != xErrno_Ok) return false;
  if (!xSimCanDrive(sim)) {
    sim_fail(sim, xErrno_InvalidContext, "simulation requires its idle owner thread");
    return false;
  }
  uint64_t       now   = xSimNowNs(sim);
  struct Horizon next  = {0};
  size_t         count = collect(sim, now, &next);
  if (!count) {
    if (target_ns <= now) return false;
    if (!next.pending || target_ns < next.at) {
      if (target_ns != UINT64_MAX) xTestClockAdvanceNs(sim->clock, target_ns - now);
      return false;
    }
    uint64_t until = next.at;
    xTestClockAdvanceNs(sim->clock, until - now);
    count = collect(sim, until, &next);
    if (!count) return false;
  }
  if (sim->steps >= sim->limit) {
    sim_fail(sim, xErrno_Timeout, "simulation step budget exhausted");
    return false;
  }
  SimChoice *item = choose(sim, count);
  if (xSimStatus(sim)) return false;
  sim->driving = true;
  ++sim->steps;
  if (item->loop) {
    item->loop->ready_since[item->kind] = 0;
    if (!sim_dispatch(item->loop, item->kind))
      sim_fail(sim, xErrno_InvalidState, "ready worker failed to dispatch");
  } else {
    sim_deliver_packet(sim);
  }
  sim->driving = false;
  return xSimStatus(sim) == xErrno_Ok;
}
