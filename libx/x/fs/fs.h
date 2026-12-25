/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fs.h - Async filesystem I/O via thread pool offload
 */
#ifndef XFS_FS_H
#define XFS_FS_H

#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <x/base/base.h>
#include <x/base/error.h>

/* ───────────────────── Types ───────────────────── */

/** File handle (returned by xFsOpOpen). */
XDEF_HANDLE(xFile);

/* Keep the existing representation of positive POSIX descriptors. Reserve
 * one non-descriptor value for fd 0 so NULL remains an absent handle. The
 * Windows backend uses the same encoding for CRT descriptors. */
XCAPI_INLINE(xFile) xFsFileFromFd(int fd) {
  if (fd < 0) return NULL;
  intptr_t value = fd == 0 ? INTPTR_MIN : fd;
#ifdef __cplusplus
  return reinterpret_cast<xFile>(value);
#else
  return (xFile)value;
#endif
}

XCAPI_INLINE(int) xFsFileFd(xFile file) {
  if (!file) return -1;
#ifdef __cplusplus
  intptr_t value = reinterpret_cast<intptr_t>(file);
  return value == INTPTR_MIN ? 0 : static_cast<int>(value);
#else
  intptr_t value = (intptr_t)file;
  return value == INTPTR_MIN ? 0 : (int)value;
#endif
}

/** Filesystem operation type. */
XDEF_ENUM(xFsOp){
  xFsOpOpen,  xFsOpClose, xFsOpRead,   xFsOpWrite,  xFsOpStat,
  xFsOpMkdir, xFsOpRmdir, xFsOpUnlink, xFsOpRename,
};

/** Stat result. */
XDEF_STRUCT(xFsStat) {
  off_t    size;
  int      mode;
  uint64_t mtime;
  uint64_t ctime;
};

/** Per-operation request. */
typedef struct xFsReq xFsReq;
typedef void (*xFsFunc)(xFsReq *req);

struct xFsReq {
  xFsOp op;
  /* Input */
  const char *path;
  void       *buf;
  size_t      len;
  off_t       offset;
  int         flags;
  int         mode;
  xFile       file;
  xFsFunc     cb; /* NULL = synchronous blocking */
  void       *arg;
  /* Output */
  xErrno  result;
  ssize_t retval;
  bool    done;     /* streaming: true = last chunk */
  int     os_error; /* POSIX errno or Windows-mapped errno, zero when unavailable */
  xFsStat stat;
  xFile   out_file; /* xFsOpOpen result */

  /* Internal */
  void *_work;
  void *_private;
#ifdef _WIN32
  /* Zero-initialize Windows requests. path takes precedence over wide_path;
   * xFsOpRename requires buf in the same encoding. */
  const wchar_t *wide_path;
#endif
};

/* ───────────────────── API ───────────────────── */

/**
 * @brief Submit an async filesystem operation.
 *
 * @p req->op specifies the operation. Required fields depend on op:
 *   Open  : path, flags, mode, cb
 *   Close : file, cb
 *   Read  : file, buf, len, offset, cb
 *   Write : file, buf, len, offset, cb
 *   Stat  : path, cb
 *   Mkdir : path, mode, cb
 *   Unlink: path, cb
 *   Rename: path (old), buf (new path), cb
 *
 * Use xFsFileFromFd and xFsFileFd to convert descriptors.
 * On Windows, a request with path == NULL and wide_path != NULL uses the
 * wide path; xFsOpRename then takes its target from buf as a wchar_t *.
 * Check result before using out_file.
 * On a system error os_error contains the worker's errno.
 *
 * Read/write complete once with @p done=true. All callbacks run on
 * the event loop thread. A failed submission schedules no callback.
 *
 * When @p cb is NULL, the call blocks until the operation completes
 * and the result is available in @p req.
 *
 * @param req  Request struct (must not be NULL).
 * @return     xErrno_Pending when queued, the operation result for a
 *             synchronous call, or an error on submission failure.
 */
XCAPI(xErrno) xFsReqSubmit(xFsReq *req);

/**
 * @brief Submit with a cleanup hook for undelivered completions.
 *
 * On loop destruction, @p on_cancel runs in place of the regular
 * callback after the worker releases the request. An explicit successful
 * xFsReqCancel suppresses both callbacks and returns ownership directly.
 * Synchronous calls and failed submissions never invoke either callback.
 */
XCAPI(xErrno) xFsReqSubmitManaged(xFsReq *req, xFsFunc on_cancel);

/**
 * @brief Cancel a pending or running fs operation.
 *
 * A successful cancellation suppresses the callback. A running system
 * call may finish first. Cancellation waits for it to stop using the
 * request so the caller may release @p req and its buffers on success.
 * Keep the request alive until either cancellation succeeds or the
 * completion callback claims it. Submit each request only once at a time.
 *
 * @param req  Request struct.
 * @return     xErrno_Ok on success, xErrno_InvalidState after dispatch or
 *             a prior cancellation, xErrno_InvalidArg for NULL.
 */
XCAPI(xErrno) xFsReqCancel(xFsReq *req);

#endif /* XFS_FS_H */
