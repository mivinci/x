/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_file_private.h - Snapshot file publication and automatic rotation.
 */

#ifndef X_TRACE_FLIGHT_FILE_PRIVATE_H
#define X_TRACE_FLIGHT_FILE_PRIVATE_H

#include <stddef.h>

#include <x/base/base.h>
#include <x/trace/flight_recorder.h>

XDEF_HANDLE(xFlightFiles);

#if X_TRACING

XCAPI_LOCAL(int)
xFlightFilesOpen(const xFlightChar *directory, size_t max_files, xFlightFiles *out);
XCAPI_LOCAL(void) xFlightFilesDestroy(xFlightFiles files);
XCAPI_LOCAL(xFlightChar *) xFlightCopyPath(const xFlightChar *path);
XCAPI_LOCAL(int)
xFlightFilesWrite(xFlightFiles files, const xFlightChar *manual_path, xFlightEncodeFunc encode,
                  xFlightSnapshot snapshot);

#endif
#endif // X_TRACE_FLIGHT_FILE_PRIVATE_H
