/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fs_win32.c - Async filesystem I/O for Windows (MSVC/MinGW)
 */

#if defined(_WIN32)

#include "fs.h"
#include "fs_private.h"

#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <windows.h>

/* ───────────────────── Error helpers ───────────────────── */

static int win32_to_errno(DWORD error) {
  switch (error) {
  case ERROR_FILE_NOT_FOUND:
  case ERROR_PATH_NOT_FOUND:
  case ERROR_INVALID_NAME:
  case ERROR_BAD_PATHNAME:
    return ENOENT;
  case ERROR_ACCESS_DENIED:
  case ERROR_PRIVILEGE_NOT_HELD:
    return EACCES;
  case ERROR_INVALID_HANDLE:
    return EBADF;
  case ERROR_FILE_EXISTS:
  case ERROR_ALREADY_EXISTS:
    return EEXIST;
  case ERROR_DIR_NOT_EMPTY:
    return ENOTEMPTY;
  case ERROR_DIRECTORY:
    return ENOTDIR;
  case ERROR_NOT_ENOUGH_MEMORY:
  case ERROR_OUTOFMEMORY:
    return ENOMEM;
  case ERROR_NOT_SUPPORTED:
    return ENOTSUP;
  case ERROR_DISK_FULL:
  case ERROR_HANDLE_DISK_FULL:
    return ENOSPC;
  case ERROR_WRITE_PROTECT:
    return EROFS;
  case ERROR_FILE_TOO_LARGE:
    return EFBIG;
  case ERROR_TOO_MANY_OPEN_FILES:
    return EMFILE;
  case ERROR_CANT_RESOLVE_FILENAME:
    return ELOOP;
  case ERROR_INVALID_PARAMETER:
  case ERROR_BAD_ARGUMENTS:
  case ERROR_SEEK:
    return EINVAL;
  default:
    return EIO;
  }
}

static int fail_code(xFsReq *r, int error) {
  r->result   = xErrno_SysError;
  r->retval   = -1;
  r->os_error = error ? error : EIO;
  return -1;
}

static int fail_errno(xFsReq *r) {
  return fail_code(r, errno);
}

static int fail_win32(xFsReq *r, DWORD error) {
  return fail_code(r, win32_to_errno(error));
}

static int invalid_arg(xFsReq *r) {
  r->result   = xErrno_InvalidArg;
  r->retval   = -1;
  r->os_error = 0;
  return -1;
}

/* ───────────────────── Open / close ───────────────────── */

static int open_file(xFsReq *r, const char *narrow, const wchar_t *wide) {
  int    access = r->flags & (O_RDONLY | O_WRONLY | O_RDWR);
  DWORD  desired;
  DWORD  disposition;
  DWORD  flags = FILE_ATTRIBUTE_NORMAL;
  HANDLE handle;
  int    fd;
  int    crt_flags;

  if (access != O_RDONLY && access != O_WRONLY && access != O_RDWR) return invalid_arg(r);
  if (access == O_WRONLY)
    desired = GENERIC_WRITE;
  else if (access == O_RDWR)
    desired = GENERIC_READ | GENERIC_WRITE;
  else {
    desired = GENERIC_READ;
    flags |= FILE_FLAG_BACKUP_SEMANTICS;
  }

  if ((r->flags & O_CREAT) && (r->flags & O_EXCL))
    disposition = CREATE_NEW;
  else if ((r->flags & O_CREAT) && (r->flags & O_TRUNC))
    disposition = CREATE_ALWAYS;
  else if (r->flags & O_CREAT)
    disposition = OPEN_ALWAYS;
  else if (r->flags & O_TRUNC)
    disposition = TRUNCATE_EXISTING;
  else
    disposition = OPEN_EXISTING;

  /* Keep the original shared-read/write/delete semantics. NULL security
   * attributes leave the native handle non-inheritable. */
  if (narrow) {
    handle = CreateFileA(narrow, desired, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, disposition, flags, NULL);
  } else {
    handle = CreateFileW(wide, desired, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, disposition, flags, NULL);
  }
  if (handle == INVALID_HANDLE_VALUE) return fail_win32(r, GetLastError());

  /* Transfer ownership to the CRT so xFile always carries a CRT descriptor. */
  crt_flags = (r->flags & (O_RDONLY | O_WRONLY | O_RDWR | O_APPEND)) | O_BINARY;
  fd        = _open_osfhandle((intptr_t)handle, crt_flags);
  if (fd < 0) {
    int error = errno;
    CloseHandle(handle);
    return fail_code(r, error);
  }
  return fd;
}

/* ───────────────────── Positional I/O ───────────────────── */

static void transfer(xFsReq *r) {
  int        fd;
  intptr_t   raw;
  HANDLE     handle;
  OVERLAPPED ov;
  uint64_t   offset;
  DWORD      count = 0;
  BOOL       ok;
  DWORD      error;

  r->done = true;
  if (!r->file) {
    invalid_arg(r);
    return;
  }
  fd = xFsFileFd(r->file);
  if (fd < 0) {
    fail_code(r, EBADF);
    return;
  }
  if (r->offset < 0 || (r->buf == NULL && r->len != 0) || r->len > UINT32_MAX ||
      r->len > (size_t)INTPTR_MAX) {
    invalid_arg(r);
    return;
  }

  raw = _get_osfhandle(fd);
  if (raw == -1) {
    fail_code(r, EBADF);
    return;
  }
  handle = (HANDLE)raw;
  memset(&ov, 0, sizeof(ov));
  offset        = (uint64_t)r->offset;
  ov.Offset     = (DWORD)(offset & UINT32_MAX);
  ov.OffsetHigh = (DWORD)(offset >> 32);

  if (r->op == xFsOpRead) {
    ok = ReadFile(handle, r->buf, (DWORD)r->len, &count, &ov);
  } else {
    ok = WriteFile(handle, r->buf, (DWORD)r->len, &count, &ov);
  }
  if (ok) {
    r->result = xErrno_Ok;
    r->retval = (ssize_t)count;
    return;
  }

  error = GetLastError();
  if (error == ERROR_HANDLE_EOF) {
    r->result = xErrno_Ok;
    r->retval = 0;
  } else if (error == ERROR_ACCESS_DENIED) {
    struct _stat64 st;
    if (r->op == xFsOpRead && _fstat64(fd, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFDIR) {
      fail_code(r, EISDIR);
    } else {
      fail_code(r, EBADF);
    }
  } else {
    fail_win32(r, error);
  }
}

/* ───────────────────── Metadata ───────────────────── */

static int fill_stat(xFsReq *r, const struct _stat64 *st) {
  if (st->st_size < 0 || (sizeof(off_t) < 8 && st->st_size > INT32_MAX)) {
    return fail_code(r, EOVERFLOW);
  }
  r->result     = xErrno_Ok;
  r->retval     = 0;
  r->stat.size  = (off_t)st->st_size;
  r->stat.mode  = st->st_mode;
  r->stat.mtime = (uint64_t)st->st_mtime * 1000;
  r->stat.ctime = (uint64_t)st->st_ctime * 1000;
  return 0;
}

static void path_operation(xFsReq *r, const char *narrow, const wchar_t *wide) {
  switch (r->op) {
  case xFsOpStat: {
    struct _stat64 st;
    int            rc = narrow ? _stat64(narrow, &st) : _wstat64(wide, &st);
    if (rc < 0) {
      fail_errno(r);
    } else {
      fill_stat(r, &st);
    }
    break;
  }
  case xFsOpMkdir:
    r->retval = narrow ? _mkdir(narrow) : _wmkdir(wide);
    if (r->retval < 0)
      fail_errno(r);
    else
      r->result = xErrno_Ok;
    break;
  case xFsOpRmdir:
    r->retval = narrow ? _rmdir(narrow) : _wrmdir(wide);
    if (r->retval < 0)
      fail_errno(r);
    else
      r->result = xErrno_Ok;
    break;
  case xFsOpUnlink:
    r->retval = narrow ? _unlink(narrow) : _wunlink(wide);
    if (r->retval < 0)
      fail_errno(r);
    else
      r->result = xErrno_Ok;
    break;
  case xFsOpRename: {
    BOOL ok;
    if (!r->buf) {
      invalid_arg(r);
      break;
    }
    if (narrow)
      ok = MoveFileA(narrow, (const char *)r->buf);
    else
      ok = MoveFileW(wide, (const wchar_t *)r->buf);
    if (!ok)
      fail_win32(r, GetLastError());
    else {
      r->result = xErrno_Ok;
      r->retval = 0;
    }
    break;
  }
  default:
    invalid_arg(r);
    break;
  }
}

/* ───────────────────── Worker ───────────────────── */

void fs_execute(xFsReq *r) {
  const char    *narrow = NULL;
  const wchar_t *wide   = NULL;

  r->os_error = 0;
  r->done     = false;
  r->retval   = -1;

  switch (r->op) {
  case xFsOpOpen:
    r->out_file = NULL;
    if (r->path)
      narrow = r->path;
    else if (r->wide_path)
      wide = r->wide_path;
    else {
      invalid_arg(r);
      break;
    }
    {
      int fd = open_file(r, narrow, wide);
      if (fd >= 0) {
        r->result   = xErrno_Ok;
        r->retval   = fd;
        r->out_file = xFsFileFromFd(fd);
      }
    }
    break;

  case xFsOpClose:
    r->done = true;
    if (!r->file) {
      r->result = xErrno_Ok;
      r->retval = 0;
    } else {
      r->retval = _close(xFsFileFd(r->file));
      if (r->retval < 0)
        fail_errno(r);
      else
        r->result = xErrno_Ok;
    }
    break;

  case xFsOpRead:
  case xFsOpWrite:
    transfer(r);
    break;

  default:
    if (r->path)
      narrow = r->path;
    else if (r->wide_path)
      wide = r->wide_path;
    else {
      invalid_arg(r);
      break;
    }
    path_operation(r, narrow, wide);
    break;
  }
}

#endif /* _WIN32 */
