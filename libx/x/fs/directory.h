/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XFS_DIRECTORY_H
#define XFS_DIRECTORY_H

#include <x/fs/fs.h>

/** Blocking directory-relative operations for use on a filesystem worker.
 * A directory pins the opened location. Children are relative, slash-separated
 * paths. Empty, dot, dot-dot and symlink components are rejected. Each
 * successful open transfers a separate handle to the caller. */
XDEF_HANDLE(xFsDirectory);

XDEF_ENUM(xFsAccess){
  xFsAccess_Read,
  xFsAccess_Update,
  xFsAccess_Create,
  xFsAccess_Exclusive,
};

XCAPI(xErrno) xFsDirectoryOpen(const char *root, xFsDirectory *out);
#ifdef _WIN32
XCAPI(xErrno) xFsDirectoryOpenWide(const wchar_t *root, xFsDirectory *out);
#endif
XCAPI(xErrno) xFsDirectoryChild(xFsDirectory root, const char *path, bool create,
                                xFsDirectory *out);
XCAPI(xErrno) xFsDirectoryLock(xFsDirectory dir);
XCAPI(xErrno) xFsDirectorySync(xFsDirectory dir);
XCAPI(void)   xFsDirectoryClose(xFsDirectory dir);
/** Opens a regular file. Writers require a single hard link. Creating a file
 * also creates missing parent directories under dir. The result is compatible
 * with xFsReq and xFsFileFd. */
XCAPI(xErrno) xFsDirectoryFile(xFsDirectory dir, const char *path, xFsAccess access, xFile *out);
/** Single-component names only. replace=false atomically fails if the
 * destination exists. No check-then-rename fallback is performed. */
XCAPI(xErrno) xFsDirectoryRename(xFsDirectory from, const char *source, xFsDirectory to,
                                 const char *dest, bool replace);

#endif // XFS_DIRECTORY_H
