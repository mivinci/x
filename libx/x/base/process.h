/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * process.h - Child exit and nonblocking standard streams on one event loop.
 */

#ifndef XBASE_PROCESS_H
#define XBASE_PROCESS_H

#include <stddef.h>

#include <x/base/base.h>
#include <x/base/error.h>

#ifdef _WIN32
typedef wchar_t xProcessChar;
#else
typedef char xProcessChar;
#endif

XDEF_HANDLE(xProcess);

XDEF_ENUM(xProcessStdio){
  xProcessStdio_Null,
  xProcessStdio_Inherit,
  xProcessStdio_Piped,
};

XDEF_ENUM(xProcessPipe){
  xProcessPipe_Stdin,
  xProcessPipe_Stdout,
  xProcessPipe_Stderr,
};

XDEF_STRUCT(xProcessConf) {
  const xProcessChar        *program;
  const xProcessChar *const *args; /**< NULL-terminated, excludes the program name. */
  const xProcessChar *const *env;  /**< NULL inherits, otherwise replaces the environment. */
  const xProcessChar        *cwd;  /**< NULL inherits the working directory. */
  xProcessStdio              in;
  xProcessStdio              out;
  xProcessStdio              err;
  int                        extend_env; /**< Overlay env on the parent environment. */
};

XDEF_STRUCT(xProcessStatus) {
  int code;
  int signal; /**< Terminating signal on POSIX, otherwise zero. */
  int error;  /**< errno if the exit status could not be collected. */
};

typedef void (*xProcessReadyFunc)(xProcess process, xProcessPipe pipe, void *ud);
typedef void (*xProcessExitFunc)(xProcess process, const xProcessStatus *status, void *ud);

/**
 * Start a child on the current event loop. All operations and callbacks are
 * on this loop. Configuration is borrowed only for the duration of Spawn.
 * On failure *out is NULL. A system error sets errno. On success on_exit
 * reports the direct child's exit once, after Spawn returns, independently
 * of pipe EOF. Either callback may destroy the handle.
 */
XCAPI(xErrno) xProcessSpawn(const xProcessConf *conf, xProcessReadyFunc on_ready,
                            xProcessExitFunc on_exit, void *ud, xProcess *out);
XCAPI(int)    xProcessPid(xProcess process);

/**
 * Transfer up to size bytes. A short transfer is valid. Again arms a
 * readiness callback for a retry. The caller owns the buffer throughout
 * the call and may release it on return. A successful empty read is EOF.
 * After on_exit, remaining buffered output can be read without waiting for
 * descendants that inherited a writer.
 */
XCAPI(xErrno) xProcessRead(xProcess process, xProcessPipe pipe, void *data, size_t size,
                           size_t *count);
XCAPI(xErrno) xProcessWrite(xProcess process, const void *data, size_t size, size_t *count);
XCAPI(void)   xProcessClosePipe(xProcess process, xProcessPipe pipe);

/** Request termination. A nonzero force skips cooperative shutdown.
 * The owner retains responsibility for collecting the exit callback. */
XCAPI(xErrno) xProcessTerminate(xProcess process, int force);

/** Release after exit. Destroying a live child is a synchronous last
 * resort for loop teardown. It suppresses callbacks and reaps the child. */
XCAPI(void) xProcessDestroy(xProcess process);

#endif // XBASE_PROCESS_H
