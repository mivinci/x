/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBASE_PIPE_PRIVATE_H
#define XBASE_PIPE_PRIVATE_H

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

/* Set both flags at creation on Linux so a concurrent exec cannot inherit
 * an endpoint. Event loop wakeups and signal handlers must never block. */
static inline int pipe_cloexec_nonblock(int fds[2]) {
#ifdef __linux__
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) return 0;
#endif
  if (pipe(fds) != 0) return -1;
  for (int i = 0; i < 2; ++i) {
    if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fds[i], F_SETFL, O_NONBLOCK) < 0) {
      int error = errno;
      close(fds[0]);
      close(fds[1]);
      fds[0] = fds[1] = -1;
      errno           = error;
      return -1;
    }
  }
  return 0;
}

#endif /* XBASE_PIPE_PRIVATE_H */
