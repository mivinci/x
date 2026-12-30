/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_SQL_ERROR_PRIVATE_H
#define X_SQL_ERROR_PRIVATE_H

#include <stdio.h>

#include <x/sql/driver.h>

static inline xSqlStep sql_error(xSqlReply *reply, xSqlErrorKind kind, int code, const char *state,
                                 const char *message) {
  xSqlError *error = &reply->error;
  error->kind      = kind;
  error->code      = code;
  snprintf(error->sqlstate, sizeof(error->sqlstate), "%.5s", state ? state : "");
  snprintf(error->message, sizeof(error->message), "%s", message ? message : "SQL error");
  return xSqlStep_Error;
}

#endif // X_SQL_ERROR_PRIVATE_H
