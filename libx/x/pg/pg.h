/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_PG_PG_H
#define X_PG_PG_H

#include <x/sql/driver.h>

/**
 * PostgreSQL driver. Connect accepts a libpq URI or conninfo string. Run every
 * Connect step and destroy on a worker. Queries use socket readiness and $1,
 * $2, ... parameters. To abandon an operation, remove its watch and destroy
 * the session. With libpq 17 or newer, destroy first attempts cancellation
 * for up to 100 ms. Disconnect rolls back any open transaction.
 *
 * Unsigned parameters use NUMERIC. Nonnegative integer NUMERIC results fitting
 * uint64_t are UInt. Other NUMERIC values retain their exact text. Database
 * errors carry the libpq result status in code and the server's SQLSTATE.
 */
XCAPI(const xSqlDriver *) xPgDriver(void);

#endif // X_PG_PG_H
