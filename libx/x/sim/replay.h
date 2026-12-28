/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * replay.h - Deterministic simulation decisions and strict replay.
 */

#ifndef XSIM_REPLAY_H
#define XSIM_REPLAY_H

#include <stdint.h>

#include <x/base/error.h>

#if X_SIMULATION

/** A single owner records or replays decisions in call order on one thread. */
XDEF_HANDLE(xSimJournal);

/** Each domain has an independent random stream. These IDs are stored on disk. */
XDEF_ENUM(xSimDomain){
  xSimDomain_Scheduler   = 0, /**< Runnable work and event ordering. */
  xSimDomain_Network     = 1, /**< Packet delivery. */
  xSimDomain_Fault       = 2, /**< Fault injection. */
  xSimDomain_Select      = 3, /**< Branch ordering. */
  xSimDomain_Balance     = 4, /**< Load balancing. */
  xSimDomain_Application = 5, /**< Caller-defined choices. */
  xSimDomain_Count,
};

/** Start an empty recording. All seeds are valid. Returns NULL on allocation failure. */
XCAPI(xSimJournal) xSimJournalCreate(uint64_t seed);

/** Release a recording or replay, including its decisions. Accepts NULL. */
XCAPI(void) xSimJournalDestroy(xSimJournal journal);

XCAPI(uint64_t) xSimJournalSeed(xSimJournal journal);

/** Number of successful choices so far. A newly loaded replay starts at zero. */
XCAPI(uint64_t) xSimJournalCount(xSimJournal journal);

/**
 * Record a uniform choice in [0, bound), or return the next recorded value after
 * matching domain, virtual time, tag, stable candidate fingerprint and bound.
 * A bound of one records an observation without advancing the random stream.
 *
 * On error returns zero and stops consuming decisions. Check xSimJournalStatus
 * for xErrno_InvalidArg (invalid domain or zero bound), xErrno_NoMemory or
 * xErrno_InvalidState (replay divergence, including an extra choice).
 */
XCAPI(uint64_t) xSimJournalChoose(xSimJournal journal, xSimDomain domain, uint64_t now_ns,
                                  uint64_t tag, uint64_t candidates, uint64_t bound);

/** First error from Choose or Finish, or xErrno_Ok. */
XCAPI(xErrno) xSimJournalStatus(xSimJournal journal);

/** Borrowed until destruction. Empty on success, otherwise includes the zero-based index. */
XCAPI(const char *) xSimJournalMessage(xSimJournal journal);

/**
 * Atomically publish the entire journal, including any unconsumed replay suffix.
 * A successful save creates or replaces a regular file. A failed save preserves
 * the previous file and leaves the journal available for retry. Returns an existing
 * journal error, xErrno_InvalidArg for a NULL or empty path, xErrno_NoMemory for
 * allocation failure or xErrno_SysError for I/O errors and non-regular destinations.
 */
XCAPI(xErrno) xSimJournalSave(xSimJournal journal, const char *path);

/**
 * Load and validate the complete file. On success the caller owns *out and must
 * destroy it. On failure *out is NULL. Returns xErrno_InvalidArg for invalid
 * arguments or malformed data, xErrno_SysError for I/O errors or xErrno_NoMemory.
 */
XCAPI(xErrno) xSimJournalLoad(const char *path, xSimJournal *out);

/** Return the journal status, recording xErrno_InvalidState for an unconsumed replay suffix. */
XCAPI(xErrno) xSimJournalFinish(xSimJournal journal);

#endif // X_SIMULATION
#endif // XSIM_REPLAY_H
