/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fs_async.c - Request ownership shared by the POSIX and Win32 backends.
 */
#include "fs_private.h"

#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <x/base/atomic.h>
#include <x/base/event.h>
#include <x/base/thread.h>

/* The loop owns the job. The application owns the request and its buffers
 * and may release them as soon as cancellation succeeds. The worker holds
 * this per-job lock only while borrowing them for the filesystem call. */
struct FsJob {
  xMutex  lock;
  xFsReq *req;
  xFsFunc on_cancel;
  bool    executed;
  bool    dispatched;
};

static void fs_job_destroy(struct FsJob *job) {
  xMutexDestroy(&job->lock);
  free(job);
}

static void *fs_worker(void *arg) {
  struct FsJob *job = arg;
  xMutexLock(&job->lock);
  if (job->req) {
    fs_execute(job->req);
    job->executed = true;
  }
  xMutexUnlock(&job->lock);
  return NULL;
}

/* An open that succeeded before cancellation has no recipient. */
static void fs_discard_result(xFsReq *req) {
  if (req->op != xFsOpOpen || req->result != xErrno_Ok) return;
#ifdef _WIN32
  CloseHandle((HANDLE)req->out_file);
#else
  close((int)req->retval);
#endif
  req->out_file = NULL;
}

static void fs_dispatch(struct FsJob *job, bool cancelled) {
  xMutexLock(&job->lock);
  xFsReq *req = job->req;
  if (req && !xAtomicXchgPtr(&req->_private, NULL, xAtomicAcqRel)) {
    /* The canceller claimed the request and is waiting for our lock.
     * Hand it the last reference instead of freeing the lock under it. */
    job->dispatched = true;
    xMutexUnlock(&job->lock);
    return;
  }
  if (req) req->_work = NULL;
  bool    executed  = job->executed;
  xFsFunc on_cancel = job->on_cancel;
  xMutexUnlock(&job->lock);
  fs_job_destroy(job);
  if (!req) return;
  if (cancelled) {
    if (executed) fs_discard_result(req);
    if (on_cancel) on_cancel(req);
  } else {
    req->cb(req);
  }
}

static void fs_done(void *arg, void *result) {
  (void)result;
  fs_dispatch(arg, false);
}

static void fs_cancel(void *arg, void *result) {
  (void)result;
  fs_dispatch(arg, true);
}

xErrno xFsReqSubmit(xFsReq *req) {
  return xFsReqSubmitManaged(req, NULL);
}

xErrno xFsReqSubmitManaged(xFsReq *req, xFsFunc on_cancel) {
  if (!req) return xErrno_InvalidArg;
  req->_private = NULL;
  req->_work    = NULL;
  if (!req->cb) {
    fs_execute(req);
    return req->result;
  }

  struct FsJob *job = calloc(1, sizeof(*job));
  if (!job) return xErrno_NoMemory;
  job->req       = req;
  job->on_cancel = on_cancel;
  xMutexInit(&job->lock);
  xMutexLock(&job->lock);
  xWork work = xWorkSubmit(NULL, fs_worker, fs_done, fs_cancel, job);
  if (!work) {
    xMutexUnlock(&job->lock);
    fs_job_destroy(job);
    return xErrno_NoMemory;
  }
  req->_work    = work;
  req->_private = job;
  xMutexUnlock(&job->lock);
  return xErrno_Pending;
}

xErrno xFsReqCancel(xFsReq *req) {
  if (!req) return xErrno_InvalidArg;
  struct FsJob *job = xAtomicXchgPtr(&req->_private, NULL, xAtomicAcqRel);
  if (!job) return xErrno_InvalidState;

  xMutexLock(&job->lock);
  bool dispatched = job->dispatched;
  bool executed   = job->executed;
  /* Detaching is sufficient even on a thread without the loop binding.
   * When possible, also let xWorkCancel skip queued work immediately. */
  if (!dispatched) xWorkCancel(req->_work);
  job->req   = NULL;
  req->_work = NULL;
  xMutexUnlock(&job->lock);
  if (dispatched) fs_job_destroy(job);
  if (executed) fs_discard_result(req);
  return xErrno_Ok;
}
