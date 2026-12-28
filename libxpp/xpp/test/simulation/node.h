/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SIMULATION_NODE_H
#define XPP_TEST_SIMULATION_NODE_H

#if defined(X_SIMULATION) && X_SIMULATION

#include <cstddef>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/runtime/core.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/vec.h>

#include <x/sim/simulation.h>

namespace xpp {
namespace test {

class Simulation;

/// A copyable handle to one machine. The controller owns its loops. Old
/// executors stay closed after a restart, even if the node reuses its IP.
class Node {
  struct State {
    State(xSim world, xSimNode node, size_t count, const tracing::Subscriber &subscriber)
        : world(world), node(node), count(count), subscriber(subscriber) {}
    xSim                world;
    xSimNode            node;
    size_t              count;
    tracing::Subscriber subscriber;
    Own<xpp::Runtime>   runtime;
  };

  struct Binding {
    explicit Binding(xEventLoop loop) {
      xEventLoopEnter(loop);
    }
    ~Binding() {
      xEventLoopLeave();
    }
  };

public:
  const char *ip() const {
    return xSimNodeIp(handle());
  }
  uint32_t id() const {
    return xSimNodeId(handle());
  }
  size_t workers() const {
    return m_state->count;
  }
  bool online() const {
    return m_state->runtime != nullptr;
  }

  xpp::Runtime &runtime() const {
    if (!online()) XPP_THROW(ExecutorClosed(), "simulation node is offline");
    return *m_state->runtime;
  }

  Executor executor(size_t index = 0) const {
    if (index >= workers()) XPP_THROW_AS(std::out_of_range, "invalid simulation worker");
    return runtime().m_executors[index];
  }

  /// Start a node entry point on the first worker. Children submitted via
  /// xpp::spawn inside it use the node's shared runtime.
  template <class Func, class... Args>
  task::JoinHandle<xpp::_::TaskResult<Func, Args...>> spawn(Func &&fn, Args &&...args) const {
    return executor().spawn(std::forward<Func>(fn), std::forward<Args>(args)...);
  }

  template <class Func, class... Args>
  task::JoinHandle<xpp::_::TaskResult<Func, Args...>> spawn_shared(Func &&fn,
                                                                   Args &&...args) const {
    return runtime().spawn(std::forward<Func>(fn), std::forward<Args>(args)...);
  }

  /// Controller operations. Abort the previous incarnation and its network
  /// resources. Restart a fresh runtime, then spawn the desired services.
  xErrno crash() const {
    if (!online()) return xErrno_InvalidState;
    if (!xSimCanDrive(m_state->world)) return xErrno_InvalidContext;
    runtime().request_stop();
    auto rc = xSimNodeCrash(handle());
    if (!xSimNodeLoop(handle(), 0)) m_state->runtime.reset();
    return rc;
  }

  xErrno restart() const {
    if (!handle() || online()) return xErrno_InvalidState;
    auto rc = xSimNodeRestart(handle());
    if (rc == xErrno_Ok) start();
    return rc;
  }

  /// Borrowed until the Simulation is destroyed.
  xSimNode handle() const {
    return m_state->node;
  }

private:
  friend class Simulation;
  friend class Network;

  Node(xSim world, xSimNode node, size_t count, const tracing::Subscriber &subscriber)
      : m_state(Arc<State>::make(world, node, count, subscriber)) {
    start();
  }

  void start() const {
    auto          state = xpp::_::RuntimeState::create(true, xSimClock(m_state->world));
    Vec<Executor> executors(workers());
    state->workers.reserve(workers());
    for (size_t i = 0; i < workers(); ++i) {
      Binding     binding(xSimNodeLoop(handle(), i));
      const auto &loop = xpp::_::current_loop();
      loop->attach(state);
      state->workers.push(ArcWeak<xpp::_::LoopState>(loop));
      executors.push(Executor::current());
    }
    m_state->runtime.reset(xpp::_::require_allocation(new (std::nothrow) xpp::Runtime(
      m_state->world, std::move(state), std::move(executors), m_state->subscriber)));
  }

  void invalidate() {
    m_state->runtime.reset();
    m_state->world = nullptr;
    m_state->node  = nullptr;
  }

  Arc<State> m_state;
};

} // namespace test
} // namespace xpp

#endif
#endif
