/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_file.c - Publish complete captures and rotate this recorder's files.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "flight_file_private.h"

#if X_TRACING

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <wchar.h>
#include <windows.h>
#define path_length wcslen
#define remove_file _wunlink
#define close_fd    _close
#define open_stream _fdopen
#else
#include <unistd.h>
#define path_length strlen
#define remove_file unlink
#define close_fd    close
#define open_stream fdopen
#endif

#include <x/base/hex.h>
#include <x/base/random.h>

struct File {
  xFlightChar *path;
  uint64_t     volume, id;
};

/* Only the exporter touches this ring. Keep identities as well as paths:
 * an application can replace an automatic snapshot with its own file. */
struct Files {
  xFlightChar *directory;
  size_t       next, capacity, count;
  struct File  saved[];
};

#ifdef _WIN32

static bool separator(xFlightChar c) {
  return c == L'\\' || c == L'/';
}

static int ensure_directory(const xFlightChar *path) {
  if (!_wmkdir(path)) return 0;
  if (errno != EEXIST) return errno;
  struct _stat64 st;
  if (_wstat64(path, &st)) return errno;
  return (st.st_mode & _S_IFDIR) ? 0 : ENOTDIR;
}

static int create_temp(const xFlightChar *path) {
  return _wopen(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                _S_IREAD | _S_IWRITE);
}

static int identify(HANDLE handle, struct File *file) {
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(handle, &info)) return EIO;
  if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
      GetFileType(handle) != FILE_TYPE_DISK)
    return EINVAL;
  file->volume = info.dwVolumeSerialNumber;
  file->id     = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
  return 0;
}

static int track_file(int fd, struct File *file) {
  return identify((HANDLE)_get_osfhandle(fd), file);
}

static int evict(const struct File *saved) {
  HANDLE h = CreateFileW(saved->path, DELETE | FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : EACCES;
  }
  struct File current = {0};
  int         error   = identify(h, &current);
  if (error == EINVAL) error = 0; /* A different type of file now owns the name. */
  if (!error && saved->volume == current.volume && saved->id == current.id) {
    FILE_DISPOSITION_INFO disposition = {TRUE};
    if (!SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof(disposition)))
      error = EACCES;
  }
  CloseHandle(h);
  return error;
}

static int publish(const xFlightChar *temp, const xFlightChar *target, bool replace) {
  DWORD attrs = GetFileAttributesW(target);
  if (attrs != INVALID_FILE_ATTRIBUTES &&
      (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT)))
    return EINVAL;
  if (MoveFileExW(temp, target, replace ? MOVEFILE_REPLACE_EXISTING : 0)) return 0;
  DWORD error = GetLastError();
  return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? EEXIST : EACCES;
}

#else

static bool separator(xFlightChar c) {
  return c == '/';
}

static int ensure_directory(const char *path) {
  if (mkdir(path, 0700) == 0) return 0;
  if (errno != EEXIST) return errno;
  struct stat st;
  if (stat(path, &st)) return errno;
  return S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
}

static int create_temp(const char *path) {
  return open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
}

static int track_file(int fd, struct File *file) {
  struct stat st;
  if (fstat(fd, &st)) return errno;
  file->volume = (uint64_t)st.st_dev;
  file->id     = (uint64_t)st.st_ino;
  return 0;
}

static int evict(const struct File *saved) {
  struct stat st;
  if (lstat(saved->path, &st)) return errno == ENOENT ? 0 : errno;
  if (!S_ISREG(st.st_mode) || saved->volume != (uint64_t)st.st_dev ||
      saved->id != (uint64_t)st.st_ino)
    return 0;
  return unlink(saved->path) && errno != ENOENT ? errno : 0;
}

static int publish(const char *temp, const char *target, bool replace) {
  if (!replace) {
    // link publishes a complete file and fails atomically if the name is taken.
    if (link(temp, target)) return errno;
    return unlink(temp) ? errno : 0;
  }
  struct stat st;
  if (lstat(target, &st) == 0) {
    if (!S_ISREG(st.st_mode)) return S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
  } else if (errno != ENOENT) {
    return errno;
  }
  return rename(temp, target) ? errno : 0;
}

#endif

xFlightChar *xFlightCopyPath(const xFlightChar *path) {
  size_t n = path_length(path);
  if (n >= SIZE_MAX / sizeof(*path)) return NULL;
  size_t       bytes = (n + 1) * sizeof(*path);
  xFlightChar *copy  = malloc(bytes);
  if (copy) memcpy(copy, path, bytes);
  return copy;
}

int xFlightFilesOpen(const xFlightChar *directory, size_t max_files, xFlightFiles *out) {
  *out = NULL;
  if (!directory || !*directory || !max_files) return EINVAL;
  if (max_files > (SIZE_MAX - sizeof(struct Files)) / sizeof(struct File)) return EOVERFLOW;
  struct Files *files = calloc(1, sizeof(*files) + max_files * sizeof(struct File));
  if (!files) return ENOMEM;
  files->directory = xFlightCopyPath(directory);
  int error        = files->directory ? ensure_directory(directory) : ENOMEM;
  if (error) {
    free(files->directory);
    free(files);
    return error;
  }
  files->capacity = max_files;
  *out            = files;
  return 0;
}

void xFlightFilesDestroy(xFlightFiles handle) {
  struct Files *files = handle;
  if (!files) return;
  for (size_t i = 0; i < files->count; ++i)
    free(files->saved[i].path);
  free(files->directory);
  free(files);
}

/* Keep the directory in its native encoding. Only the generated leaf is ASCII. */
static xFlightChar *make_path(const xFlightChar *base, size_t length, const char *leaf) {
  size_t n = strlen(leaf);
  if (length > SIZE_MAX / sizeof(*base) - n - 2) return NULL;
  xFlightChar *path = malloc((length + n + 2) * sizeof(*path));
  if (!path) return NULL;
  memcpy(path, base, length * sizeof(*path));
  if (length && !separator(path[length - 1])) path[length++] = '/';
  for (size_t i = 0; i <= n; ++i)
    path[length + i] = (xFlightChar)leaf[i];
  return path;
}

static int encode_file(int fd, xFlightEncodeFunc encode, xFlightSnapshot snap, struct File *saved) {
  FILE *stream = open_stream(fd, "wb");
  if (!stream) {
    int error = errno;
    close_fd(fd);
    return error;
  }
  int error = saved ? track_file(fd, saved) : 0;
  if (!error) error = encode(stream, snap);
  if (!error && ferror(stream)) error = EIO;
  if (fclose(stream) && !error) error = errno ? errno : EIO;
  return error < 0 ? EIO : error;
}

int xFlightFilesWrite(xFlightFiles handle, const xFlightChar *manual_path, xFlightEncodeFunc encode,
                      xFlightSnapshot snapshot) {
  struct Files      *files  = handle;
  const xFlightChar *base   = manual_path ? manual_path : files->directory;
  size_t             length = path_length(base);
  if (manual_path) {
    while (length && !separator(base[length - 1]))
      --length;
  }

  uint8_t random[16];
  char    hex[XHEX_ENCODE_MAXLEN(sizeof(random))];
  size_t  size = sizeof(hex);
  if (xRandomBytes(random, sizeof(random)) != xErrno_Ok ||
      xHexEncode(random, sizeof(random), hex, &size) != 0)
    return EIO;
  char leaf[64];
  snprintf(leaf, sizeof(leaf), ".xpp-flight-%s.tmp", hex);
  xFlightChar *temp = make_path(base, length, leaf);
  if (!temp) return ENOMEM;
  int fd = create_temp(temp);
  if (fd < 0) {
    int error = errno;
    free(temp);
    return error;
  }

  struct File saved = {0};
  int         error = encode_file(fd, encode, snapshot, manual_path ? NULL : &saved);
  if (!error && !manual_path) {
    snprintf(leaf, sizeof(leaf), "xpp-flight-%s.json", hex);
    saved.path = make_path(base, length, leaf);
    if (!saved.path) error = ENOMEM;
  }
  if (!error) error = publish(temp, manual_path ? manual_path : saved.path, manual_path != NULL);
  if (error) remove_file(temp);
  free(temp);
  if (error || manual_path) {
    free(saved.path);
    return error;
  }

  // Manual files never enter the retention ring. Recycle a slot only
  // after publishing its successor, preserving history on write failure.
  struct File *old = &files->saved[files->next];
  if (old->path) {
    error = evict(old);
    if (error) {
      evict(&saved);
      free(saved.path);
      return error;
    }
    free(old->path);
  }
  *old = saved;
  if (files->count < files->capacity) ++files->count;
  if (++files->next == files->capacity) files->next = 0;
  return 0;
}

#endif // X_TRACING
