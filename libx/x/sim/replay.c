/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * replay.c - Deterministic simulation decisions and strict replay.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "replay.h"

#if X_SIMULATION

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

XDEF_STRUCT(xSimDecision) {
  xSimDomain domain;
  uint64_t   now_ns;
  uint64_t   tag;
  uint64_t   candidates;
  uint64_t   bound;
  uint64_t   value;
};

XDEF_STRUCT(xSimJournal_) {
  uint64_t      seed;
  uint64_t      streams[xSimDomain_Count];
  xSimDecision *decisions;
  size_t        capacity;
  size_t        length;
  size_t        consumed;
  bool          replay;
  xErrno        status;
  char          message[160];
};

static uint64_t splitmix64(uint64_t *state) {
  *state += UINT64_C(0x9e3779b97f4a7c15);
  uint64_t value = *state;
  value          = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  value          = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

static uint64_t uniform(uint64_t *stream, uint64_t bound) {
  if (bound == 1) return 0;
  /* Reject the lowest 2^64 mod bound values so the remaining range divides evenly. */
  uint64_t threshold = (UINT64_C(0) - bound) % bound;
  uint64_t value;
  do {
    value = splitmix64(stream);
  } while (value < threshold);
  return value % bound;
}

xSimJournal xSimJournalCreate(uint64_t seed) {
  xSimJournal_ *journal = calloc(1, sizeof(*journal));
  if (!journal) return NULL;
  journal->seed = seed;
  for (int i = 0; i < xSimDomain_Count; ++i)
    journal->streams[i] = splitmix64(&seed);
  return journal;
}

void xSimJournalDestroy(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  if (!journal) return;
  free(journal->decisions);
  free(journal);
}

uint64_t xSimJournalSeed(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  return journal ? journal->seed : 0;
}

uint64_t xSimJournalCount(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  return journal ? journal->consumed : 0;
}

xErrno xSimJournalStatus(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  return journal ? journal->status : xErrno_InvalidArg;
}

const char *xSimJournalMessage(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  return journal ? journal->message : "invalid journal";
}

static xErrno fail(xSimJournal_ *journal, xErrno status, const char *reason) {
  journal->status = status;
  snprintf(journal->message, sizeof(journal->message), "decision %zu: %s", journal->consumed,
           reason);
  return status;
}

static bool matches(xSimJournal_ *journal, const char *field, uint64_t expected, uint64_t actual) {
  if (expected == actual) return true;
  char reason[112];
  snprintf(reason, sizeof(reason), "%s mismatch (expected %" PRIu64 ", got %" PRIu64 ")", field,
           expected, actual);
  fail(journal, xErrno_InvalidState, reason);
  return false;
}

static xSimDecision *append_decision(xSimJournal_ *journal) {
  if (journal->length == journal->capacity) {
    if (journal->capacity > SIZE_MAX / sizeof(xSimDecision) / 2) return NULL;
    size_t        capacity  = journal->capacity ? 2 * journal->capacity : 16;
    xSimDecision *decisions = realloc(journal->decisions, capacity * sizeof(*decisions));
    if (!decisions) return NULL;
    journal->decisions = decisions;
    journal->capacity  = capacity;
  }
  return &journal->decisions[journal->length++];
}

uint64_t xSimJournalChoose(xSimJournal handle, xSimDomain domain, uint64_t now_ns, uint64_t tag,
                           uint64_t candidates, uint64_t bound) {
  xSimJournal_ *journal = handle;
  if (!journal || journal->status != xErrno_Ok) return 0;
  if (domain < 0 || domain >= xSimDomain_Count || !bound) {
    fail(journal, xErrno_InvalidArg, !bound ? "zero bound" : "invalid domain");
    return 0;
  }

  xSimDecision *decision;
  if (journal->replay) {
    if (journal->consumed == journal->length) {
      fail(journal, xErrno_InvalidState, "replay exhausted");
      return 0;
    }
    decision = &journal->decisions[journal->consumed];
    if (!matches(journal, "domain", decision->domain, domain) ||
        !matches(journal, "now_ns", decision->now_ns, now_ns) ||
        !matches(journal, "tag", decision->tag, tag) ||
        !matches(journal, "candidates", decision->candidates, candidates) ||
        !matches(journal, "bound", decision->bound, bound))
      return 0;
  } else {
    decision = append_decision(journal);
    if (!decision) {
      fail(journal, xErrno_NoMemory, "cannot append decision");
      return 0;
    }
    uint64_t value = uniform(&journal->streams[domain], bound);
    *decision      = (xSimDecision){domain, now_ns, tag, candidates, bound, value};
  }
  ++journal->consumed;
  return decision->value;
}

xErrno xSimJournalFinish(xSimJournal handle) {
  xSimJournal_ *journal = handle;
  if (!journal) return xErrno_InvalidArg;
  if (journal->status != xErrno_Ok) return journal->status;
  if (journal->consumed != journal->length)
    return fail(journal, xErrno_InvalidState, "unconsumed replay decision");
  return xErrno_Ok;
}

/* Version 1 uses little-endian u64s. The 24-byte header holds magic/version,
 * seed and count. Each 41-byte decision holds a one-byte domain followed by
 * now_ns, tag, candidates, bound and value. */
static const uint8_t magic[8] = {'X', 'S', 'I', 'M', 'J', 'N', 'L', 1};

static void put_u64(uint8_t *bytes, uint64_t value) {
  for (unsigned i = 0; i < 8; ++i)
    bytes[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_u64(const uint8_t *bytes) {
  uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i)
    value |= (uint64_t)bytes[i] << (8 * i);
  return value;
}

static bool write_journal(FILE *file, const xSimJournal_ *journal) {
  uint8_t header[24];
  memcpy(header, magic, sizeof(magic));
  put_u64(header + 8, journal->seed);
  put_u64(header + 16, journal->length);
  if (fwrite(header, 1, sizeof(header), file) != sizeof(header)) return false;

  for (size_t i = 0; i < journal->length; ++i) {
    const xSimDecision *decision = &journal->decisions[i];
    uint8_t             bytes[41];
    bytes[0] = (uint8_t)decision->domain;
    put_u64(bytes + 1, decision->now_ns);
    put_u64(bytes + 9, decision->tag);
    put_u64(bytes + 17, decision->candidates);
    put_u64(bytes + 25, decision->bound);
    put_u64(bytes + 33, decision->value);
    if (fwrite(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) return false;
  }
  return !ferror(file);
}

/* fdopen transfers ownership only on success. Close before publishing so
 * buffered write errors leave the previous journal intact. */
static bool write_and_close(int fd, const xSimJournal_ *journal) {
  FILE *file = fdopen(fd, "wb");
  if (!file) {
    close(fd);
    return false;
  }
  bool ok = write_journal(file, journal);
  return fclose(file) == 0 && ok;
}

xErrno xSimJournalSave(xSimJournal handle, const char *path) {
  xSimJournal_ *journal = handle;
  if (!journal || !path || !*path) return xErrno_InvalidArg;
  if (journal->status != xErrno_Ok) return journal->status;

  /* Follow the flight recorder's regular-file replacement policy. */
  struct stat st;
  if (lstat(path, &st) == 0) {
    if (!S_ISREG(st.st_mode)) return xErrno_SysError;
  } else if (errno != ENOENT) {
    return xErrno_SysError;
  }

  /* Use a short, exclusive sibling even when the destination is at NAME_MAX. */
  static const char leaf[] = ".xpp-sim-XXXXXX";
  const char       *slash  = strrchr(path, '/');
  size_t            prefix = slash ? (size_t)(slash + 1 - path) : 0;
  if (prefix > SIZE_MAX - sizeof(leaf)) return xErrno_NoMemory;
  char *temp = malloc(prefix + sizeof(leaf));
  if (!temp) return xErrno_NoMemory;
  memcpy(temp, path, prefix);
  memcpy(temp + prefix, leaf, sizeof(leaf));
  /* Keep even a new destination named like our template distinct from the temporary file. */
  if (path[prefix] == '.') temp[prefix] = '_';
  int  fd = mkstemp(temp);
  bool ok = false;
  if (fd >= 0) {
    ok = write_and_close(fd, journal) && rename(temp, path) == 0;
    if (!ok) unlink(temp);
  }
  free(temp);
  return ok ? xErrno_Ok : xErrno_SysError;
}

static xErrno read_journal(FILE *file, xSimJournal_ *journal) {
  uint8_t header[24];
  if (fread(header, 1, sizeof(header), file) != sizeof(header) ||
      memcmp(header, magic, sizeof(magic)) != 0)
    return xErrno_InvalidArg;

  journal->replay = true;
  journal->seed   = get_u64(header + 8);
  uint64_t count  = get_u64(header + 16);
  if (count > SIZE_MAX / sizeof(xSimDecision)) return xErrno_InvalidArg;

  /* Grow only for complete, validated records, never from the declared count alone. */
  for (uint64_t i = 0; i < count; ++i) {
    uint8_t bytes[41];
    if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) return xErrno_InvalidArg;
    uint64_t bound = get_u64(bytes + 25);
    uint64_t value = get_u64(bytes + 33);
    if (bytes[0] >= xSimDomain_Count || value >= bound) return xErrno_InvalidArg;
    xSimDecision *decision = append_decision(journal);
    if (!decision) return xErrno_NoMemory;
    *decision = (xSimDecision){
      bytes[0], get_u64(bytes + 1), get_u64(bytes + 9), get_u64(bytes + 17), bound, value};
  }
  return fgetc(file) == EOF ? xErrno_Ok : xErrno_InvalidArg;
}

xErrno xSimJournalLoad(const char *path, xSimJournal *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!path || !*path) return xErrno_InvalidArg;
  FILE *file = fopen(path, "rb");
  if (!file) return xErrno_SysError;
  xSimJournal_ *journal = calloc(1, sizeof(*journal));
  xErrno        status  = journal ? read_journal(file, journal) : xErrno_NoMemory;
  if (ferror(file)) status = xErrno_SysError;
  if (fclose(file) != 0) status = xErrno_SysError;
  if (status != xErrno_Ok) {
    xSimJournalDestroy(journal);
    return status;
  }
  *out = journal;
  return xErrno_Ok;
}

#endif // X_SIMULATION
