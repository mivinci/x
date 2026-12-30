/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <iostream>
#include <utility>

#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/serde/macros.h>
#include <xpp/sql.h>
#include <xpp/sql/sqlite.h>
#include <xpp/string.h>

struct User {
  int         id;
  xpp::String name;
};
XPP_SERDE(User, (id), (name))

static xpp::Promise<xpp::sql::Result<xpp::sql::ExecuteResult>>
create_user(const xpp::sql::Transaction<xpp::sql::Sqlite> &tx) {
  return xpp::sql::query("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL)")
    .execute(tx)
    .and_then([&tx](xpp::sql::ExecuteResult) {
      return xpp::sql::query("INSERT INTO users (id, name) VALUES (?1, ?2)")
        .bind(1)
        .bind("Ada")
        .execute(tx);
    });
}

static xpp::Promise<xpp::sql::Result<User>> write_and_read(xpp::sql::SqlitePool pool) {
  return pool.with_transaction(create_user)
    .and_then([pool](xpp::sql::ExecuteResult) {
      return xpp::sql::query_as<User>("SELECT id, name FROM users WHERE id = ?1")
        .bind(1)
        .fetch_one(pool);
    })
    .then([pool](xpp::sql::Result<User> user) {
      return pool.close().then(
        [user](xpp::sql::Result<void> closed) mutable -> xpp::sql::Result<User> {
          if (user && !closed) return xpp::err(std::move(closed).unwrap_err());
          return std::move(user);
        });
    });
}

static xpp::Promise<int> run() {
  // Each SQLite :memory: connection has its own database.
  return xpp::sql::SqlitePool::builder()
    .max_connections(1)
    .connect(":memory:")
    .and_then(write_and_read)
    .then([](xpp::sql::Result<User> result) {
      XPP_IF_OK(user, result) {
        std::cout << user->id << " " << user->name << '\n';
        return 0;
      }
      std::cerr << result.unwrap_err().message().to_string() << '\n';
      return 1;
    });
}

int main() {
  auto built = xpp::Runtime::builder().build();
  XPP_IF_OK(runtime, built) {
    return runtime->block_on(run);
  }
  std::cerr << xpp::runtime_error_message(built.unwrap_err()) << '\n';
  return 1;
}
