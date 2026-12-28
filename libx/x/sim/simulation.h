/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XSIM_SIMULATION_H
#define XSIM_SIMULATION_H

#include <x/base/base.h>

#if X_SIMULATION

#include <stdint.h>
#include <sys/socket.h>

#include <x/base/event.h>
#include <x/sim/replay.h>

typedef struct xSim_     *xSim;
typedef struct xSimNode_ *xSimNode;

XDEF_ENUM(xSimPolicy){
  xSimPolicy_Random,
  xSimPolicy_Fifo,
  xSimPolicy_RoundRobin,
  xSimPolicy_Bounded,
};

/** Controller-side counts at one instant. Ready pinned entries include
 * wakeups. Shared tasks include suspended tasks, counted once per scheduler. */
XDEF_STRUCT(xSimStats) {
  size_t online_nodes;
  size_t workers;
  size_t timers;
  size_t posts;
  size_t pinned_ready;
  size_t shared_tasks;
};

/**
 * One calling thread drives an isolated world. The world owns all nodes, loops
 * and the journal. A crash retires the node's loops, a restart creates new ones.
 * Run ordinary asynchronous code on these loops through xSimStep only.
 */
XCAPI(xSim)   xSimCreate(uint64_t seed);
XCAPI(xErrno) xSimReplay(const char *path, xSim *out);
XCAPI(void)   xSimDestroy(xSim sim);
/** True between steps on the thread which created the world. */
XCAPI(bool)        xSimCanDrive(xSim sim);
XCAPI(xSimJournal) xSimDecisions(xSim sim);
XCAPI(xErrno) xSimConfigure(xSim sim, xSimPolicy policy, uint64_t switches, uint64_t max_steps);
/** Names are case-insensitive. The resolver reserves localhost and IP literals. */
XCAPI(xSimNode)   xSimAddNode(xSim sim, const char *name, size_t workers);
XCAPI(xEventLoop) xSimNodeLoop(xSimNode node, size_t worker);
/** Queue a virtual worker's final teardown after admission has closed and
 * its tasks have drained. The loop is borrowed until the exit step. */
XCAPI(void)         xSimRequestExit(xEventLoop loop);
XCAPI(const char *) xSimNodeIp(xSimNode node);
XCAPI(uint32_t)     xSimNodeId(xSimNode node);
XCAPI(xErrno)       xSimNodeCrash(xSimNode node);
XCAPI(xErrno)       xSimNodeRestart(xSimNode node);
XCAPI(xSim)         xSimCurrent(void);
XCAPI(xSimNode)     xSimCurrentNode(void);
XCAPI(uint64_t)     xSimWorkerId(void);
XCAPI(xTestClock)   xSimClock(xSim sim);
/** Borrow a virtual clock for controller-side submission and capture. The
 * caller retains it through restoration of the previous binding. */
XCAPI(xTestClock) xSimSwapClock(xTestClock clock);
/** Include the first poll of a suspended task in the next dispatch's
 * candidate fingerprint. A retained clock remains safe for late wakes. */
XCAPI(void)     xSimNoteWake(xTestClock clock, uint64_t first_poll, bool aborting);
XCAPI(uint64_t) xSimNowNs(xSim sim);
XCAPI(uint64_t) xSimSteps(xSim sim);
/** Collect pending work without polling, consuming decisions or advancing time. */
XCAPI(xSimStats) xSimGetStats(xSim sim);

/** Dispatch one post, task poll, timer, I/O notification, packet or worker exit. Skip idle
 * time to the earliest event up to target_ns. UINT64_MAX means no upper bound.
 * False means quiescence or a sticky failure reported by xSimStatus. */
XCAPI(bool)         xSimStep(xSim sim, uint64_t target_ns);
XCAPI(xErrno)       xSimStatus(xSim sim);
XCAPI(const char *) xSimMessage(xSim sim);
XCAPI(xErrno)       xSimFinish(xSim sim);
XCAPI(uint64_t)     xSimChoose(xSim sim, xSimDomain domain, uint64_t tag, uint64_t bound);

/** Resolve a literal address, localhost or a simulated node. The returned
 * delay applies to successes and errors, including injected DNS failures. */
XCAPI(xErrno) xSimResolve(const char *name, int family, struct sockaddr_storage *address,
                          socklen_t *length, uint64_t *delay_ms);
XCAPI(void)   xSimDnsDelay(xSim sim, uint64_t delay_ms);
XCAPI(xErrno) xSimDnsFail(xSim sim, const char *name, xErrno error);

#endif
#endif
