/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBASE_PROCESS_PRIVATE_H
#define XBASE_PROCESS_PRIVATE_H

#include <x/base/process.h>

// The returned pointer table borrows the strings in both input arrays.
XCAPI_LOCAL(int)
xProcessEnvironment(const xProcessConf *conf, const xProcessChar *const *inherited,
                    const xProcessChar ***out);

#ifndef _WIN32
#include <sys/types.h>

#include <x/base/event.h>

// The same per-child watch serves the collecting command executor and
// the pull-based process API. No process-global SIGCHLD handler is needed.
typedef void (*xChildExitFunc)(void *arg, const xProcessStatus *status);

XDEF_STRUCT(xChildWatch) {
  pid_t          pid;
  xEventSource   source;
  int            pidfd;
  xTimer         timer;
  xChildExitFunc callback;
  void          *arg;
};

XCAPI_LOCAL(xErrno)
xChildWatchStart(xChildWatch *watch, pid_t pid, xChildExitFunc callback, void *arg);
XCAPI_LOCAL(void) xChildWatchStop(xChildWatch *watch);

#endif
#endif // XBASE_PROCESS_PRIVATE_H
