/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_MYSQL_MYSQL_H
#define X_MYSQL_MYSQL_H

#include <x/sql/driver.h>

/**
 * Blocking MySQL driver for mysql://[user[:password]@]host[:port]/database.
 * Use brackets for IPv6 and ?socket=/path for a local Unix socket. Components
 * may be percent-encoded. Connect sets the statement cache capacity and the
 * connector's I/O timeouts, rounded up to seconds.
 *
 * Queries use native prepared statements with ? slots. Exact decimals and
 * temporal columns are returned as text. Rows are fetched one at a time.
 * Serialize steps and destruction on workers. To abandon a stream, destroy
 * the session after its current step returns.
 */
XCAPI(const xSqlDriver *) xMysqlDriver(void);

#endif // X_MYSQL_MYSQL_H
