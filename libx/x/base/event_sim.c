/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <x/base/memory.h>
#include <x/sim/simulation_private.h>

static void destroy(struct xEventLoop_ *loop) {
  timer_heap_destroy(loop);
  timer_pool_destroy(loop);
  xHeapDestroy(loop->timer_heap);
  loop_wait_inflight(loop);
  loop_cleanup_done(loop);
  event_work_pool_destroy(loop);
  source_array_free(&loop->sources);
}

/* A level notification remains ready until the application drains it.
 * Edge registrations remember only the conditions already delivered.
 * Re-arming a mask starts a new observation, even with the same bits. */
static int find_ready(SimLoop *loop, struct xPollEvent_ *out, uint64_t *subject) {
  struct xEventSourceArray_ *sources = &loop->base.sources;
  int                        found   = 0;
  for (size_t i = 0; i < sources->len; ++i) {
    size_t                index = (loop->cursor + i) % sources->len;
    struct xEventSource_ *src   = sources->items[index];
    if (src->deleted || !src->mask || (found && !src->delivered)) continue;
    uint64_t   id   = 0;
    xEventMask mask = sim_socket_ready(loop->node, src->fd, &id) & src->mask;
    src->delivered &= mask;
    mask &= ~src->delivered;
    if (!mask || found) continue;
    if (subject) {
      *subject = sim_mix(id, (uint64_t)mask);
      /* Observe drains on the other registrations before the driver can
       * deliver a new packet, even if this source stays ready. */
      found = 1;
      continue;
    }
    out->type      = X_POLL_FD;
    out->fd        = src->fd;
    out->mask      = mask;
    out->user_data = src;
    if (!src->level_triggered) src->delivered |= mask;
    loop->cursor = (index + 1) % sources->len;
    return 1;
  }
  return found;
}

bool sim_io_ready(SimLoop *loop, uint64_t *subject) {
  return find_ready(loop, NULL, subject) != 0;
}

static int poll_one(struct xEventLoop_ *loop, struct xPollEvent_ *events, int capacity,
                    int timeout) {
  (void)timeout;
  return capacity > 0 ? find_ready((SimLoop *)loop, events, NULL) : 0;
}

static void wake(struct xEventLoop_ *loop) {
  /* The driver observes published work directly, without a wake pipe. */
  xAtomicStore(&loop->wake_pending, 0, xAtomicRelease);
}

static int backend_fd(struct xEventLoop_ *loop) {
  (void)loop;
  return -1;
}

static xErrno add(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  uint64_t id = 0;
  sim_socket_ready(((SimLoop *)loop)->node, src->fd, &id);
  if (!id) return xErrno_InvalidArg;
  return xErrno_Ok;
}

static xErrno modify(struct xEventLoop_ *loop, struct xEventSource_ *src, xEventMask mask) {
  (void)loop;
  if (src->deleted) return xErrno_InvalidState;
  src->mask      = mask;
  src->delivered = 0;
  return xErrno_Ok;
}

static xErrno remove_source(struct xEventLoop_ *loop, struct xEventSource_ *src) {
  source_array_remove(&loop->sources, src);
  return xErrno_Ok;
}

static xErrno signal_watch(struct xEventLoop_ *loop, int signo, xSignalFunc fn) {
  (void)loop;
  (void)signo;
  (void)fn;
  return xErrno_NotSupported;
}

static const struct xEventBackend_ backend = {
  .size    = sizeof(SimLoop),
  .destroy = destroy,
  .poll    = poll_one,
  .wake    = wake,
  .fd      = backend_fd,
  .add     = add,
  .mod     = modify,
  .del     = remove_source,
  .signal  = signal_watch,
};

SimLoop *sim_create_loop(xSimNode node, uint64_t id) {
  SimLoop *loop = calloc(1, sizeof(*loop));
  if (!loop) return NULL;
  loop->node             = node;
  loop->id               = id;
  loop->base.backend     = &backend;
  loop->base.simulation  = node->sim;
  loop->base.timer_owner = loop_thread_id();
  loop->base.ready_batch = 1;
  loop->base.timer_heap  = xHeapCreate(timer_cmp, timer_set_idx, 0);
  if (!loop->base.timer_heap) {
    free(loop);
    return NULL;
  }
  xListInit(&loop->base.ready_timers);
  loop->base.test_clock = node->sim->clock;
  xRetain(loop->base.test_clock);
  return loop;
}

void xSimRequestExit(xEventLoop handle) {
  struct xEventLoop_ *loop = handle;
  if (loop && loop->backend == &backend)
    xAtomicStore(&((SimLoop *)loop)->exiting, true, xAtomicRelease);
}

static SimLoop *current(void) {
  struct xEventLoop_ *loop = xEventLoopCurrent();
  return loop && loop->backend == &backend ? (SimLoop *)loop : NULL;
}

xSimNode xSimCurrentNode(void) {
  SimLoop *loop = current();
  return loop ? loop->node : NULL;
}

xSim xSimCurrent(void) {
  xSimNode node = xSimCurrentNode();
  return node ? node->sim : NULL;
}

uint64_t xSimWorkerId(void) {
  SimLoop *loop = current();
  return loop ? loop->id : 0;
}
