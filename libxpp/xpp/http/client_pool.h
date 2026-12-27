/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_CLIENT_POOL_H
#define XPP_HTTP_CLIENT_POOL_H

#include <atomic>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/http/header.h>
#include <xpp/option.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>

#include <x/base/time.h>
#include <x/http/client_pool.h>

namespace xpp {
namespace http {
namespace _ {

struct ClientPool;
struct ClientGroup;
// A request waiting for another loop's negotiation remains owned by
// its source loop, including its total timeout.
struct RouteWait : xList {
  void (*resume)(RouteWait *, bool closing);
};

// Only user handles hold this identity strongly. Each pool keeps a weak
// reference, so allocator address reuse cannot alias a later Client.
struct ClientState {
  ~ClientState();

  xHttpClientConf config{};
  xTlsConf        tls{};
  Option<CString> user_agent, proxy, no_proxy, ca;
  HeaderMap       headers;
  bool            error_for_status = true;

  sys::_::Mutex            mutex;
  Vec<ArcWeak<ClientPool>> pools;
};

struct ClientTable {
  Vec<Arc<ClientPool>> entries;
};

// A remote transfer counts as outstanding through the first response
// chunk. Only the origin loop selects a route. The target records the
// time spent in its queue and retires the outstanding transfer.
struct Forwarding {
  std::atomic<size_t>   outstanding{0};
  std::atomic<uint64_t> cost{0};
  uint64_t              last = 0;
};

struct ClientPool : xpp::_::LoopTask, xpp::_::ReadyTask {
  enum Signal : unsigned {
    Retry   = 1,
    Reclaim = 2,
    Close   = 4
  };
  ClientPool(const xpp::_::LoopRef &owner, ClientTable &table, const Arc<ClientState> &state)
      : owner(owner), loop(xEventLoopCurrent()), table(table), identity(state.get()), state(state) {
    xListInit(&pending);
    cancel   = [](LoopTask *task) { static_cast<ClientPool *>(task)->close(); };
    dispatch = [](xpp::_::ReadyTask *task, bool closing) {
      auto    *pool = static_cast<ClientPool *>(task);
      auto     keep = pool->queued.take();
      unsigned work = pool->signals.exchange(0, std::memory_order_acq_rel);
      if (closing || !pool->handle) return;
      if (work & Close)
        pool->close();
      else
        pool->retry(work);
    };
  }

  // The first signal takes a queue reference. Dispatch moves it out before
  // clearing the bits, so another producer can immediately enqueue again.
  void signal(unsigned bits) {
    if (signals.fetch_or(bits, std::memory_order_acq_rel)) return;
    queued = self.upgrade();
    if (!owner->enqueue(this)) queued = none;
  }

  void                           close();
  void                           retry(unsigned work);
  static Option<Arc<ClientPool>> get(const Arc<ClientState> &state, const xpp::_::LoopRef &owner,
                                     void (*stop_upload)(void *));

  const xpp::_::LoopRef      owner;
  const xEventLoop           loop;
  ClientTable               &table;
  const ClientState *const   identity;
  const ArcWeak<ClientState> state;
  ArcWeak<ClientPool>        self;
  Option<Arc<ClientGroup>>   group;
  xHttpClient                handle = nullptr; // owner only
  std::atomic<unsigned>      signals{0};
  Option<Arc<ClientPool>>    queued;
  std::atomic<uint64_t>      reclaim_generation{0};
  xList                      pending;
  void                       resume_pending(bool closing);
  struct ForwardRoute {
    uint64_t        origin;
    Arc<Forwarding> stats;
  };
  Vec<ForwardRoute> forwarded;
};

struct RoutePlan {
  Option<Arc<ClientPool>> target;
  uint64_t                generation = 0;
  uint64_t                dial       = 0;
  bool                    wait       = false;
  Option<Arc<Forwarding>> forwarding;
};

// One group per (Client, multi-worker Runtime). Connections stay entirely
// on the owner loop. The only cross-loop data is credits, provisional
// handshake records and versioned session hints.
struct ClientGroup {
  ClientGroup(const xpp::_::RuntimeRef &runtime, const xHttpClientConf &conf)
      : runtime(runtime), max_requests(conf.max_requests), max_connections(conf.max_connections),
        per_origin(conf.max_connections_per_origin) {}

  struct Session {
    ArcWeak<ClientPool> pool;
    xHttpRouteHint      hint;
    bool                available;
  };
  struct Dial {
    ArcWeak<ClientPool> pool;
    uint64_t            id;
    uint64_t            origin;
    unsigned            protocols;
  };
  // Retry runs the entire local queue. One registration per source loop
  // also bounds the list when requests to different origins time out.
  using Waiters = Vec<ArcWeak<ClientPool>>;

  void wake(Waiters &queue) {
    for (auto &wait : queue) {
      auto pool = wait.upgrade();
      if (pool) pool.as_deref()->signal(ClientPool::Retry);
    }
    queue.clear();
  }

  static void block(Waiters &queue, ClientPool &pool) {
    for (const auto &wait : queue)
      if (wait == pool.self) return;
    queue.push(pool.self);
  }

  // Called with mutex held. Only the owner may retire an idle connection,
  // so a reclamation request still has to wait for release().
  bool make_room(uint64_t origin, bool reclaim) {
    size_t used = 0;
    for (auto key : slots)
      if (key == origin) ++used;
    if (used < per_origin && slots.len() < max_connections) return true;
    if (!reclaim) return false;
    uint64_t key = used >= per_origin ? origin : 0;
    for (const auto &s : sessions) {
      if (!s.hint.idle || (key && s.hint.origin != key)) continue;
      auto target = s.pool.upgrade();
      if (!target) continue;
      target.as_deref()->reclaim_generation.store(s.hint.generation, std::memory_order_relaxed);
      target.as_deref()->signal(ClientPool::Reclaim);
      break;
    }
    return false;
  }

  bool acquire(ClientPool &pool, uint64_t origin, bool fallback) {
    sys::_::Lock guard(mutex);
    // Race two transports only if both fit without an eviction.
    if (!make_room(origin, !fallback)) {
      if (!fallback) block(blocked, pool);
      return false;
    }
    slots.push(origin);
    return true;
  }

  void release(uint64_t origin) {
    sys::_::Lock guard(mutex);
    for (size_t i = 0; i < slots.len(); ++i) {
      if (slots[i] == origin) {
        slots.swap_remove(i);
        break;
      }
    }
    wake(blocked);
    // A full remote session can have a waiter on another origin's slot.
    wake(negotiating);
  }

  void session(ClientPool &pool, const xHttpRouteHint &hint, bool available) {
    sys::_::Lock guard(mutex);
    if (hint.idle) {
      wake(blocked);
      wake(negotiating);
    }
    for (size_t i = 0; i < sessions.len(); ++i) {
      auto &session = sessions[i];
      if (session.pool != pool.self || session.hint.generation != hint.generation) continue;
      if (hint.retired) {
        sessions.swap_remove(i);
        wake(negotiating);
      } else {
        if (available && !session.available) wake(negotiating);
        session.hint      = hint;
        session.available = available;
      }
      return;
    }
    if (!hint.retired) {
      sessions.push(Session{pool.self, hint, available});
      dialing.retain([&](const Dial &d) {
        return d.pool != pool.self || d.origin != hint.origin || d.protocols != hint.protocols;
      });
    }
    wake(negotiating);
  }

  void finish_dial(uint64_t id) {
    sys::_::Lock guard(mutex);
    for (size_t i = 0; i < dialing.len(); ++i) {
      if (dialing[i].id == id) {
        dialing.swap_remove(i);
        wake(negotiating);
        return;
      }
    }
  }

  RoutePlan                           route(ClientPool &source, const xHttpRouteHint &request);
  const ArcWeak<xpp::_::RuntimeState> runtime;
  const size_t                        max_requests, max_connections, per_origin;
  std::atomic<size_t>                 requests{0};
  sys::_::Mutex                       mutex;
  Vec<uint64_t>                       slots;
  Vec<Session>                        sessions;
  Vec<Dial>                           dialing;
  Waiters                             blocked;
  Waiters                             negotiating;
  uint64_t                            serial = 0;
};

inline RoutePlan ClientGroup::route(ClientPool &source, const xHttpRouteHint &request) {
  RoutePlan    plan;
  sys::_::Lock guard(mutex);
  bool         local_dial  = false;
  bool         remote_dial = false;
  for (const auto &dial : dialing) {
    if (dial.origin != request.origin || dial.protocols != request.protocols) continue;
    if (dial.pool == source.self)
      local_dial = true;
    else
      remote_dial = true;
  }

  const Session *best        = nullptr;
  bool           remote_full = false;
  for (const auto &s : sessions) {
    if (s.hint.origin != request.origin || !(request.protocols & (1u << s.hint.version))) continue;
    if (s.pool == source.self) continue;
    if (s.hint.version == xHttpVersion_H1) continue;
    if (!s.available) {
      remote_full = true;
      continue;
    }
    if (!best || s.hint.version > best->hint.version) best = &s;
  }

  if (best) {
    auto target = best->pool.upgrade();
    if (target) {
      Option<Arc<Forwarding>> stats;
      for (auto &entry : source.forwarded) {
        if (entry.origin == request.origin) {
          stats = entry.stats;
          break;
        }
      }
      if (!stats) {
        if (source.forwarded.len() >= max_connections) source.forwarded.swap_remove(0);
        auto counters = Arc<Forwarding>::make();
        source.forwarded.push(ClientPool::ForwardRoute{request.origin, counters});
        stats = std::move(counters);
      }
      auto *traffic = stats.as_deref();
      auto  now     = xMonoNs();
      if (now - traffic->last > best->hint.connect_ns)
        traffic->cost.store(0, std::memory_order_relaxed);
      traffic->last = now;
      bool expand   = traffic->outstanding.load(std::memory_order_relaxed) ||
                    (best->hint.version == xHttpVersion_H2 && best->hint.connect_ns &&
                     traffic->cost.load(std::memory_order_relaxed) >= best->hint.connect_ns);
      if (!expand || local_dial || !make_room(request.origin, false)) {
        plan.generation = best->hint.generation;
        plan.target     = std::move(target);
        plan.forwarding = std::move(stats);
        return plan;
      }
      traffic->cost.store(0, std::memory_order_relaxed);
    }
  }
  if (local_dial) return plan;
  // Wait for either stream credit or a connection slot. A different
  // origin may be holding that slot with an idle connection.
  if (!best && (remote_dial || (remote_full && !make_room(request.origin, true)))) {
    block(negotiating, source);
    plan.wait = true;
    return plan;
  }
  plan.dial = ++serial;
  dialing.push(Dial{source.self, plan.dial, request.origin, request.protocols});
  return plan;
}

// The admission follows a request across the queue, transfer and redirects.
// A rejected or dropped operation returns it without a special cleanup path.
struct Admission {
  Admission()                                 = default;
  Admission(Admission &&) noexcept            = default;
  Admission &operator=(Admission &&) noexcept = delete;
  void       swap(Admission &other) noexcept {
    group.swap(other.group);
    forwarding.swap(other.forwarding);
    std::swap(dial, other.dial);
  }
  ~Admission() {
    responded();
    if (group) group.as_deref()->requests.fetch_sub(1, std::memory_order_relaxed);
  }

  bool acquire(ClientPool &pool) {
    auto *g = pool.group.as_deref();
    if (!g) return true;
    if (g->requests.fetch_add(1, std::memory_order_relaxed) >= g->max_requests) {
      g->requests.fetch_sub(1, std::memory_order_relaxed);
      return false;
    }
    group = pool.group;
    return true;
  }

  void responded() {
    if (forwarding) {
      forwarding.as_deref()->outstanding.fetch_sub(1, std::memory_order_relaxed);
      forwarding = none;
    }
    if (dial && group) {
      group.as_deref()->finish_dial(dial);
      dial = 0;
    }
  }

  Option<Arc<ClientGroup>> group;
  Option<Arc<Forwarding>>  forwarding;
  uint64_t                 dial = 0;
};

inline ClientState::~ClientState() {
  for (auto &entry : pools) {
    auto  pool = entry.upgrade();
    auto *p    = pool.as_deref();
    if (!p) continue;
    if (p->owner->is_owner())
      p->close();
    else
      p->signal(ClientPool::Close);
  }
}

inline void ClientPool::resume_pending(bool closing) {
  // Take a snapshot. A retry may encounter another handshake and requeue.
  xList batch;
  xListInit(&batch);
  while (!xListEmpty(&pending)) {
    auto *waiter = pending.next;
    xListDel(waiter);
    xListAddTail(&batch, waiter);
  }
  while (!xListEmpty(&batch)) {
    auto *waiter = static_cast<RouteWait *>(batch.next);
    xListDel(waiter);
    waiter->resume(waiter, closing || !handle);
  }
}

inline void ClientPool::retry(unsigned work) {
  xHttpClientPoolWake(handle,
                      work & Reclaim ? reclaim_generation.load(std::memory_order_relaxed) : 0);
  resume_pending(false);
}

inline void ClientPool::close() {
  if (!handle) return;
  xListDel(static_cast<xpp::_::LoopTask *>(this));
  auto client = handle;
  handle      = nullptr;
  bool rebind = loop != xEventLoopCurrent();
  if (rebind) xEventLoopEnter(loop);
  resume_pending(true);
  xHttpClientDestroy(client);
  if (rebind) xEventLoopLeave();
}

inline Option<Arc<ClientPool>> ClientPool::get(const Arc<ClientState> &state,
                                               const xpp::_::LoopRef  &owner,
                                               void (*stop_upload)(void *)) {
  auto &table = owner->local<ClientTable>();
  for (const auto &pool : table.entries)
    if (pool->identity == state.get() && pool->handle) return pool;

  auto pool    = Arc<ClientPool>::make(owner, table, state);
  pool->self   = ArcWeak<ClientPool>(pool);
  auto runtime = owner->runtime();
  {
    sys::_::Lock guard(state->mutex);
    state->pools.retain([](const ArcWeak<ClientPool> &p) { return !p.is_expired(); });
    if (runtime && runtime.as_deref()->workers.len() > 1) {
      auto                          rt = runtime.take();
      ArcWeak<xpp::_::RuntimeState> key(rt);
      for (auto &entry : state->pools) {
        auto peer = entry.upgrade();
        if (peer && peer.as_deref()->group && peer.as_deref()->group.as_deref()->runtime == key) {
          pool->group = peer.as_deref()->group;
          break;
        }
      }
      if (!pool->group) pool->group = Arc<ClientGroup>::make(rt, state->config);
    }
    state->pools.push(pool->self);
  }

  pool->handle = xHttpClientCreate(&state->config);
  if (!pool->handle) return none;
  xHttpPoolHooks hooks{};
  hooks.arg         = pool.get();
  hooks.stop_upload = stop_upload;
  if (pool->group) {
    hooks.acquire = [](void *arg, uint64_t origin, int fallback) -> int {
      auto &p = *static_cast<ClientPool *>(arg);
      return p.group.as_deref()->acquire(p, origin, fallback != 0);
    };
    hooks.release = [](void *arg, uint64_t origin) {
      static_cast<ClientPool *>(arg)->group.as_deref()->release(origin);
    };
    hooks.session = [](void *arg, const xHttpRouteHint *hint, int available) {
      auto &p = *static_cast<ClientPool *>(arg);
      p.group.as_deref()->session(p, *hint, available != 0);
    };
  }
  // Destroy can be deferred by an active C callback. Keep the pool in the
  // table until the last connection and every callback have retired.
  hooks.destroy = [](void *arg) {
    auto &entries = static_cast<ClientPool *>(arg)->table.entries;
    for (size_t i = 0; i < entries.len(); ++i) {
      if (entries[i].get() == arg) {
        entries.swap_remove(i);
        return;
      }
    }
  };
  xHttpClientSetPoolHooks(pool->handle, &hooks);
  table.entries.push(pool);
  owner->track(pool.get());
  return pool;
}

} // namespace _
} // namespace http
} // namespace xpp

#endif // XPP_HTTP_CLIENT_POOL_H
