/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SQL_MYSQL_H
#define XPP_SQL_MYSQL_H

#include <xpp/sql/encode.h>
#include <xpp/sql/pool.h>

#include <x/mysql/mysql.h>

namespace xpp {
namespace sql {

struct MySql {
  static const xSqlDriver *driver() noexcept {
    return xMysqlDriver();
  }
  static _::Dialect dialect() noexcept {
    return _::Dialect::MySql;
  }
};

using MySqlPool = Pool<MySql>;

} // namespace sql
} // namespace xpp

#endif // XPP_SQL_MYSQL_H
