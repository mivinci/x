/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fs.c - Async filesystem I/O implementation
 */
#include "fs.h"

#include "fs_private.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ───────────────────── Worker ───────────────────── */

void fs_execute(xFsReq *r) {
  int fd;
  r->os_error = 0;

  switch (r->op) {
  case xFsOpOpen:
    do {
      r->retval = open(r->path, r->flags, (mode_t)r->mode);
    } while (r->retval < 0 && errno == EINTR);
    r->result   = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    r->out_file = xFsFileFromFd((int)r->retval);
    break;

  case xFsOpClose:
    r->done = true;
    if (r->file) {
      fd        = xFsFileFd(r->file);
      r->retval = close(fd);
    } else {
      r->retval = 0;
    }
    r->result = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    break;

  case xFsOpRead:
  case xFsOpWrite: {
    fd = xFsFileFd(r->file);
    if (fd < 0) {
      r->result = xErrno_InvalidArg;
      r->retval = -1;
      r->done   = true;
      break;
    }
    do {
      r->retval = r->op == xFsOpRead ? pread(fd, r->buf, r->len, r->offset)
                                     : pwrite(fd, r->buf, r->len, r->offset);
    } while (r->retval < 0 && errno == EINTR);
    r->result = r->retval < 0 ? xErrno_SysError : xErrno_Ok;
    r->done   = true;
    break;
  }

  case xFsOpStat: {
    struct stat st;
    if (stat(r->path, &st) < 0) {
      r->result = xErrno_SysError;
      r->retval = -1;
    } else {
      r->result     = xErrno_Ok;
      r->retval     = 0;
      r->stat.size  = st.st_size;
      r->stat.mode  = st.st_mode;
      r->stat.mtime = (uint64_t)st.st_mtime * 1000;
      r->stat.ctime = (uint64_t)st.st_ctime * 1000;
    }
    break;
  }

  case xFsOpMkdir:
    r->retval = mkdir(r->path, (mode_t)r->mode);
    r->result = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    break;

  case xFsOpUnlink:
    r->retval = unlink(r->path);
    r->result = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    break;

  case xFsOpRmdir:
    r->retval = rmdir(r->path);
    r->result = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    break;

  case xFsOpRename:
    r->retval = rename(r->path, r->buf);
    r->result = (r->retval < 0) ? xErrno_SysError : xErrno_Ok;
    break;

  default:
    r->result = xErrno_InvalidArg;
    r->retval = -1;
    break;
  }
  if (r->result == xErrno_SysError) r->os_error = errno;
}
