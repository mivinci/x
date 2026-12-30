/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_SQLITE_H
#define XPP_SQL_SQLITE_H

#include <xpp/sql/encode.h>
#include <xpp/sql/pool.h>

#include <x/sqlite/sqlite.h>

namespace xpp {
namespace sql {

struct Sqlite {
  static const xSqlDriver *driver() noexcept {
    return xSqliteDriver();
  }
  static _::Dialect dialect() noexcept {
    return _::Dialect::Sqlite;
  }
};

using SqlitePool = Pool<Sqlite>;

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_SQLITE_H
