/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "directory.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)

static xErrno failure(int code) {
  errno = code;
  if (code == ENOENT) return xErrno_NotFound;
  if (code == EEXIST) return xErrno_AlreadyExists;
  return xErrno_SysError;
}

static bool valid(const char *part) {
  return part && part[0] && strcmp(part, ".") && strcmp(part, "..") && !strchr(part, '/') &&
         !strchr(part, '\\');
}

xErrno xFsDirectoryOpen(const char *root, xFsDirectory *out) {
  if (!out || !root || !*root) return xErrno_InvalidArg;
  int fd = open(root, DIR_FLAGS);
  *out   = xFsFileFromFd(fd);
  return fd < 0 ? failure(errno) : xErrno_Ok;
}

void xFsDirectoryClose(xFsDirectory dir) {
  if (dir) close(xFsFileFd(dir));
}

xErrno xFsDirectoryLock(xFsDirectory dir) {
  if (!dir) return xErrno_InvalidArg;
  if (!flock(xFsFileFd(dir), LOCK_EX | LOCK_NB)) return xErrno_Ok;
  return errno == EWOULDBLOCK ? xErrno_Busy : failure(errno);
}

xErrno xFsDirectorySync(xFsDirectory dir) {
  if (!dir) return xErrno_InvalidArg;
  int rc;
  do {
    rc = fsync(xFsFileFd(dir));
  } while (rc && errno == EINTR);
  return rc ? failure(errno) : xErrno_Ok;
}

static int descend(int parent, const char *part, bool create) {
  if (!valid(part)) {
    errno = EINVAL;
    return -1;
  }
  int fd = openat(parent, part, DIR_FLAGS);
  if (fd >= 0 || !create || errno != ENOENT) return fd;
  if (mkdirat(parent, part, 0700) && errno != EEXIST) return -1;
  if (fsync(parent)) return -1;
  return openat(parent, part, DIR_FLAGS);
}

static int fileAt(int parent, const char *name, xFsAccess access) {
  if (!valid(name)) {
    errno = EINVAL;
    return -1;
  }
  int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
  flags |= access == xFsAccess_Read ? O_RDONLY : O_RDWR;
  if (access >= xFsAccess_Create) flags |= O_CREAT;
  if (access == xFsAccess_Exclusive) flags |= O_EXCL;
  int fd = openat(parent, name, flags, 0600);
  if (fd < 0) return -1;
  struct stat st;
  int         error = 0;
  if (fstat(fd, &st))
    error = errno;
  else if (!S_ISREG(st.st_mode) || (access != xFsAccess_Read && st.st_nlink != 1))
    error = EINVAL;
  else if (access >= xFsAccess_Create && fsync(parent))
    error = errno;
  if (!error) return fd;
  close(fd);
  errno = error;
  return -1;
}

static xErrno relative(xFsDirectory dir, const char *path, bool directory, xFsAccess access,
                       xFile *out) {
  if (!dir || !out || !path || !*path || access < xFsAccess_Read || access > xFsAccess_Exclusive)
    return xErrno_InvalidArg;
  *out       = NULL;
  char *copy = malloc(strlen(path) + 1);
  if (!copy) return xErrno_NoMemory;
  char *part   = strcpy(copy, path);
  int   root   = xFsFileFd(dir);
  int   parent = root, next, error;
  for (;;) {
    char *slash = strchr(part, '/');
    if (slash) *slash = 0;
    if (slash || directory)
      next = descend(parent, part, access >= xFsAccess_Create);
    else
      next = fileAt(parent, part, access);
    error = errno;
    if (parent != root) close(parent);
    if (!slash || next < 0) break;
    parent = next;
    part   = slash + 1;
  }
  free(copy);
  *out = xFsFileFromFd(next);
  return next < 0 ? failure(error) : xErrno_Ok;
}

xErrno xFsDirectoryChild(xFsDirectory root, const char *path, bool create, xFsDirectory *out) {
  return relative(root, path, true, create ? xFsAccess_Create : xFsAccess_Read, out);
}

xErrno xFsDirectoryFile(xFsDirectory dir, const char *path, xFsAccess access, xFile *out) {
  return relative(dir, path, false, access, out);
}

xErrno xFsDirectoryRename(xFsDirectory from, const char *source, xFsDirectory to, const char *dest,
                          bool replace) {
  if (!from || !to || !valid(source) || !valid(dest)) return xErrno_InvalidArg;
  int a = xFsFileFd(from);
  int b = xFsFileFd(to);
  if (replace) return renameat(a, source, b, dest) ? failure(errno) : xErrno_Ok;
#if defined(__APPLE__)
  int rc = renameatx_np(a, source, b, dest, RENAME_EXCL);
#elif defined(__linux__) && defined(RENAME_NOREPLACE)
  int rc = renameat2(a, source, b, dest, RENAME_NOREPLACE);
#else
  return xErrno_NotSupported;
#endif
#if defined(__APPLE__) || (defined(__linux__) && defined(RENAME_NOREPLACE))
  return rc ? failure(errno) : xErrno_Ok;
#endif
}
#else
#include "fs_private.h"

#include <io.h>
#include <windows.h>
#include <winternl.h>

#ifndef __MINGW32__
// The Windows SDK exposes NtCreateFile but only a subset of the information
// classes in winternl.h. MinGW supplies both declarations.
NTSYSAPI NTSTATUS NTAPI             NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                                         FILE_INFORMATION_CLASS);
static const FILE_INFORMATION_CLASS FileRenameInformation = (FILE_INFORMATION_CLASS)10;
#endif

typedef struct {
  HANDLE handle;
  HANDLE lock;
} Directory;

static xErrno winError(DWORD error) {
  errno = fs_win32_errno(error);
  if (errno == ENOENT) return xErrno_NotFound;
  if (errno == EEXIST) return xErrno_AlreadyExists;
  if (error == ERROR_SHARING_VIOLATION) return xErrno_Busy;
  return xErrno_SysError;
}

static xErrno convert(const char *text, wchar_t **out) {
  if (!text || !*text) return xErrno_InvalidArg;
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
  if (n <= 0 || n > 32767) return xErrno_InvalidArg;
  *out = malloc((size_t)n * sizeof(wchar_t));
  if (!*out) return xErrno_NoMemory;
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, *out, n)) return xErrno_Ok;
  free(*out);
  return xErrno_InvalidArg;
}

static bool valid(const wchar_t *part) {
  size_t n = wcslen(part);
  return n && n <= 255 && part[n - 1] != L'.' && part[n - 1] != L' ' &&
         !wcspbrk(part, L"/\\:*?\"<>|");
}

static xErrno adopt(HANDLE handle, xFsDirectory *out) {
  Directory *dir = calloc(1, sizeof(*dir));
  if (!dir) {
    CloseHandle(handle);
    return xErrno_NoMemory;
  }
  dir->handle = handle;
  *out        = dir;
  return xErrno_Ok;
}

xErrno xFsDirectoryOpenWide(const wchar_t *root, xFsDirectory *out) {
  if (!root || !*root || !out) return xErrno_InvalidArg;
  *out = NULL;
  HANDLE handle =
    CreateFileW(root, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (handle == INVALID_HANDLE_VALUE) return winError(GetLastError());
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(handle, &info) ||
      !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    CloseHandle(handle);
    return xErrno_InvalidArg;
  }
  return adopt(handle, out);
}

xErrno xFsDirectoryOpen(const char *root, xFsDirectory *out) {
  wchar_t *wide;
  xErrno   err = convert(root, &wide);
  if (err) return err;
  err = xFsDirectoryOpenWide(wide, out);
  free(wide);
  return err;
}

void xFsDirectoryClose(xFsDirectory value) {
  Directory *dir = value;
  if (!dir) return;
  if (dir->lock) CloseHandle(dir->lock);
  CloseHandle(dir->handle);
  free(dir);
}

// Each child is opened relative to a live directory handle. Never re-resolve
// a checked prefix through a DOS path, particularly across reparse points.
static xErrno openAt(HANDLE parent, wchar_t *part, ACCESS_MASK desired, ULONG disposition,
                     ULONG kind, ULONG share, HANDLE *out) {
  if (!valid(part)) return xErrno_InvalidArg;
  UNICODE_STRING name = {0};
  name.Buffer         = part;
  name.Length = name.MaximumLength = (USHORT)(wcslen(part) * sizeof(wchar_t));
  OBJECT_ATTRIBUTES attributes     = {0};
  attributes.Length                = sizeof(attributes);
  attributes.RootDirectory         = parent;
  attributes.ObjectName            = &name;
  attributes.Attributes            = OBJ_CASE_INSENSITIVE;
  IO_STATUS_BLOCK status;
  NTSTATUS        rc =
    NtCreateFile(out, desired | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &status, NULL,
                 FILE_ATTRIBUTE_NORMAL, share, disposition,
                 kind | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
  if (rc < 0) return winError(RtlNtStatusToDosError(rc));
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(*out, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      ((desired & FILE_WRITE_DATA) && kind == FILE_NON_DIRECTORY_FILE &&
       info.nNumberOfLinks != 1)) {
    CloseHandle(*out);
    return xErrno_InvalidArg;
  }
  return xErrno_Ok;
}

static xErrno relative(Directory *dir, const char *path, bool directory, xFsAccess access,
                       HANDLE *out) {
  if (!dir || !out || access < xFsAccess_Read || access > xFsAccess_Exclusive)
    return xErrno_InvalidArg;
  wchar_t *wide;
  xErrno   err = convert(path, &wide);
  if (err) return err;
  HANDLE   parent = dir->handle;
  wchar_t *part   = wide;
  for (;;) {
    wchar_t *slash = wcschr(part, L'/');
    if (slash) *slash = 0;
    bool        child   = slash || directory;
    ACCESS_MASK desired = child ? FILE_TRAVERSE | FILE_LIST_DIRECTORY : FILE_GENERIC_READ;
    if (!child && access != xFsAccess_Read) desired |= FILE_GENERIC_WRITE;
    ULONG disposition = access >= xFsAccess_Create ? FILE_OPEN_IF : FILE_OPEN;
    if (!child && access == xFsAccess_Exclusive) disposition = FILE_CREATE;
    err = openAt(parent, part, desired, disposition,
                 child ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, out);
    if (parent != dir->handle) CloseHandle(parent);
    if (err || !slash) break;
    parent = *out;
    part   = slash + 1;
  }
  free(wide);
  return err;
}

xErrno xFsDirectoryChild(xFsDirectory root, const char *path, bool create, xFsDirectory *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  HANDLE child;
  xErrno err = relative(root, path, true, create ? xFsAccess_Create : xFsAccess_Read, &child);
  return err ? err : adopt(child, out);
}

xErrno xFsDirectoryFile(xFsDirectory dir, const char *path, xFsAccess access, xFile *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  HANDLE handle;
  xErrno err = relative(dir, path, false, access, &handle);
  if (err) return err;
  int fd =
    _open_osfhandle((intptr_t)handle, _O_BINARY | (access == xFsAccess_Read ? _O_RDONLY : _O_RDWR));
  if (fd < 0) {
    CloseHandle(handle);
    return xErrno_SysError;
  }
  *out = xFsFileFromFd(fd);
  return xErrno_Ok;
}

xErrno xFsDirectoryLock(xFsDirectory value) {
  Directory *dir = value;
  if (!dir) return xErrno_InvalidArg;
  if (dir->lock) return xErrno_Ok;
  wchar_t lock_name[] = L".lock";
  HANDLE  lock;
  xErrno  err = openAt(dir->handle, lock_name, FILE_GENERIC_WRITE, FILE_OPEN_IF,
                       FILE_NON_DIRECTORY_FILE, 0, &lock);
  if (!err) dir->lock = lock;
  return err;
}

xErrno xFsDirectorySync(xFsDirectory value) {
  // Directory handles have no Windows equivalent of POSIX fsync. File data
  // and the staged record are flushed before the atomic rename.
  return value ? xErrno_Ok : xErrno_InvalidArg;
}

xErrno xFsDirectoryRename(xFsDirectory src, const char *source, xFsDirectory dst, const char *dest,
                          bool replace) {
  Directory *from = src, *to = dst;
  if (!from || !to) return xErrno_InvalidArg;
  wchar_t *old_name, *new_name;
  xErrno   err = convert(source, &old_name);
  if (err) return err;
  err = convert(dest, &new_name);
  if (!err) {
    if (!valid(new_name)) err = xErrno_InvalidArg;
    HANDLE handle;
    if (!err)
      err = openAt(from->handle, old_name, DELETE, FILE_OPEN, 0,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &handle);
    if (!err) {
      DWORD             n      = (DWORD)(sizeof(wchar_t) * wcslen(new_name));
      DWORD             size   = (DWORD)sizeof(FILE_RENAME_INFO) + n;
      FILE_RENAME_INFO *rename = calloc(1, size);
      if (!rename)
        err = xErrno_NoMemory;
      else {
        rename->ReplaceIfExists = replace;
        rename->RootDirectory   = to->handle;
        rename->FileNameLength  = n;
        memcpy(rename->FileName, new_name, n);
        // Keep the destination relative to the pinned directory. The Win32
        // wrapper rejects a non-null RootDirectory with ERROR_INVALID_PARAMETER.
        IO_STATUS_BLOCK status;
        NTSTATUS rc = NtSetInformationFile(handle, &status, rename, size, FileRenameInformation);
        if (rc < 0) err = winError(RtlNtStatusToDosError(rc));
        free(rename);
      }
      CloseHandle(handle);
    }
    free(new_name);
  }
  free(old_name);
  return err;
}
#endif
