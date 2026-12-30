/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_POSTGRES_H
#define XPP_SQL_POSTGRES_H

#include <xpp/sql/encode.h>
#include <xpp/sql/pool.h>

#include <x/pg/pg.h>

namespace xpp {
namespace sql {

struct Postgres {
  static const xSqlDriver *driver() noexcept {
    return xPgDriver();
  }
  static _::Dialect dialect() noexcept {
    return _::Dialect::Postgres;
  }
};

using PgPool = Pool<Postgres>;

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_POSTGRES_H
