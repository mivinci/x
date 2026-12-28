/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SIMULATION_NETWORK_H
#define XPP_TEST_SIMULATION_NETWORK_H

#if defined(X_SIMULATION) && X_SIMULATION

#include <xpp/test/simulation/node.h>

#include <x/sim/network.h>

namespace xpp {
namespace test {

/// A live bidirectional link. Changes affect subsequent transmissions.
/// Holding a link also suspends delivery of traffic already in transit.
class Link {
public:
  Link &latency(uint64_t ms) {
    return set(&xSimLink::latency_ms, ms);
  }
  Link &bandwidth(uint64_t bytes_per_second) {
    return set(&xSimLink::bandwidth, bytes_per_second);
  }
  Link &buffer_size(size_t bytes) {
    return set(&xSimLink::buffer_size, bytes);
  }
  Link &loss(double probability) {
    return set(&xSimLink::loss, probability);
  }
  Link &duplicate(double probability) {
    return set(&xSimLink::duplicate, probability);
  }
  Link &reorder(double probability) {
    return set(&xSimLink::reorder, probability);
  }
  xErrno status() const {
    return m_status;
  }

private:
  friend class Network;
  Link(const Node &a, const Node &b) : m_a(a), m_b(b) {}

  template <class T> Link &set(T xSimLink::*field, T value) {
    if (m_status != xErrno_Ok) return *this;
    xSimLink config;
    m_status = xSimGetLink(m_a.handle(), m_b.handle(), &config);
    if (m_status == xErrno_Ok) {
      config.*field = value;
      m_status      = xSimSetLink(m_a.handle(), m_b.handle(), &config);
    }
    return *this;
  }

  Node   m_a, m_b;
  xErrno m_status = xErrno_Ok;
};

class Network {
public:
  Link link(const Node &a, const Node &b) const {
    Link result(a, b);
    if (!contains(a, b)) result.m_status = xErrno_InvalidArg;
    return result;
  }
  xErrno latency(const Node &a, const Node &b, uint64_t ms) const {
    return link(a, b).latency(ms).status();
  }
  xErrno loss(const Node &a, const Node &b, double probability) const {
    return link(a, b).loss(probability).status();
  }
  xErrno partition(const Node &a, const Node &b) const {
    return link(a, b).set(&xSimLink::partitioned, true).status();
  }
  xErrno repair(const Node &a, const Node &b) const {
    return link(a, b).set(&xSimLink::partitioned, false).status();
  }
  xErrno hold(const Node &a, const Node &b) const {
    return link(a, b).set(&xSimLink::held, true).status();
  }
  xErrno release(const Node &a, const Node &b) const {
    return link(a, b).set(&xSimLink::held, false).status();
  }
  xErrno disconnect(const Node &a, const Node &b) const {
    return contains(a, b) ? xSimDisconnect(a.handle(), b.handle()) : xErrno_InvalidArg;
  }
  void dns_delay(uint64_t ms) const {
    xSimDnsDelay(m_state->world, ms);
  }
  xErrno dns_fail(const char *name, xErrno error) const {
    return xSimDnsFail(m_state->world, name, error);
  }
  xSimNetworkStats stats() const {
    return xSimNetworkGetStats(m_state->world);
  }

private:
  friend class Simulation;
  struct State {
    explicit State(xSim sim) : world(sim) {}
    xSim world;
  };
  explicit Network(const Arc<State> &state) : m_state(state) {}
  bool contains(const Node &a, const Node &b) const {
    return m_state->world && m_state->world == a.m_state->world &&
           m_state->world == b.m_state->world;
  }
  Arc<State> m_state;
};

} // namespace test
} // namespace xpp

#endif
#endif
