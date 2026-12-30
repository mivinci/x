/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_SQLITE_SQLITE_H
#define X_SQLITE_SQLITE_H

#include <x/sql/driver.h>

/**
 * Blocking SQLite driver. Connect accepts a filename, a file: URI or :memory:.
 * SQLite stores booleans and unsigned values as signed integers. Unsigned
 * parameters above INT64_MAX fail to encode. Integer expressions return Int,
 * while BOOL, BOOLEAN and UNSIGNED columns preserve their declared type.
 * Destroying a session finalizes its statements and rolls back any open transaction.
 */
XCAPI(const xSqlDriver *) xSqliteDriver(void);

#endif // X_SQLITE_SQLITE_H
