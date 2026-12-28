/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XSIM_NETWORK_H
#define XSIM_NETWORK_H

#include <x/sim/simulation.h>

#if X_SIMULATION

/** Symmetric links. Delay is one-way. Bandwidth is in bytes per second
 * per direction, zero selects unlimited. Loss and duplication are probabilities.
 * A partition drops datagrams and stalls reliable traffic. A hold delays both. */
XDEF_STRUCT(xSimLink) {
  uint64_t latency_ms;
  uint64_t bandwidth;
  size_t   buffer_size;
  double   loss;
  double   duplicate;
  double   reorder;
  bool     partitioned;
  bool     held;
};

XDEF_STRUCT(xSimNetworkStats) {
  size_t   sockets;
  size_t   pending;
  size_t   buffered;
  uint64_t delivered;
  uint64_t dropped;
};

XCAPI(xErrno)           xSimGetLink(xSimNode a, xSimNode b, xSimLink *out);
XCAPI(xErrno)           xSimSetLink(xSimNode a, xSimNode b, const xSimLink *config);
XCAPI(xErrno)           xSimDisconnect(xSimNode a, xSimNode b);
XCAPI(xSimNetworkStats) xSimNetworkGetStats(xSim sim);

#endif
#endif
