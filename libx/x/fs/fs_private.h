/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */
#ifndef XFS_FS_PRIVATE_H
#define XFS_FS_PRIVATE_H

#include "fs.h"

/* Platform-specific synchronous operation, also used by the pool worker. */
XCAPI_LOCAL(void) fs_execute(xFsReq *req);
#ifdef _WIN32
XCAPI_LOCAL(int) fs_win32_errno(unsigned long error);
#endif

#endif /* XFS_FS_PRIVATE_H */
