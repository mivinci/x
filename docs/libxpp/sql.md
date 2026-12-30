# SQL

Include `<xpp/sql.h>` and the header for each driver you use. Pass a pool
to run a statement on any available connection. Pass a connection or a
transaction to keep several statements on the same session.

## Build and run the example

All drivers are off by default. Enable any combination and link each driver
explicitly, even if the application already links `xpp`.

| CMake option | Client library | Link target | Driver header | Pool in `xpp::sql` |
| --- | --- | --- | --- | --- |
| `X_SQL_SQLITE` | SQLite 3.37+ | `xpp::sqlite` | `<xpp/sql/sqlite.h>` | `SqlitePool` |
| `X_SQL_POSTGRES` | libpq | `xpp::pg` | `<xpp/sql/postgres.h>` | `PgPool` |
| `X_SQL_MYSQL` | mysqlclient or libmariadb | `xpp::mysql` | `<xpp/sql/mysql.h>` | `MySqlPool` |

For example, `target_link_libraries(app PRIVATE xpp::sqlite)` brings in
`xpp::sql` and the C driver `xsqlite`. The other C targets are `xpg` and
`xmysql`. For MySQL, CMake uses pkg-config to find mysqlclient or
MariaDB Connector/C (`libmariadb`).

Build `libxpp/examples/sql.cpp` from the repository root. It calls
`pool.with_transaction(create_user)` to create a table and insert a user.
The pool commits both statements before the example reads the user back.

```sh
cmake -S . -B build-sql -G Ninja -DCMAKE_CXX_STANDARD=11 -DX_SQL_SQLITE=ON
cmake --build build-sql --target xpp_sql_example
build-sql/libxpp/xpp_sql_example
```

The program prints `1 Ada`. Each SQLite `:memory:` connection has its own
database. The example makes the single-connection default explicit.

With GoogleTest and `XPP_BUILD_TESTS=ON`, build `sql_driver_test` and run
`ctest --test-dir build-sql -R '^sql_driver_test$' --output-on-failure`.
SQLite runs in memory. Set `XPP_SQL_POSTGRES_URL` or `XPP_SQL_MYSQL_URL`
to run the corresponding cases against a test database.

## Run a query in C++11

This program prints `Ada`. Save the result of `build()` so you can report startup
errors. [`XPP_IF_OK`](result.md#binding-an-ok-value) borrows the runtime for one
call to [`block_on`](promise/executor.md#start-a-runtime). The root task returns
a promise for the whole operation. Use
[`and_then`](promise/then.md) to run the query after table creation succeeds
and `then` to close the pool on either outcome.

```cpp
#include <iostream>
#include <utility>

#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/sql.h>
#include <xpp/sql/sqlite.h>
#include <xpp/string.h>

xpp::Promise<int> show_user(xpp::sql::SqlitePool pool) {
  return xpp::sql::query("CREATE TABLE users AS SELECT ?1 AS id, ?2 AS name")
    .bind(1)
    .bind("Ada")
    .execute(pool)
    .and_then([pool](xpp::sql::ExecuteResult) {
      return xpp::sql::query_scalar<xpp::String>("SELECT name FROM users WHERE id = ?1")
        .bind(1)
        .fetch_one(pool);
    })
    .then([pool](xpp::sql::Result<xpp::String> result) {
      return pool.close().then([result](xpp::sql::Result<void> closed) {
        if (!closed) return 1;
        XPP_IF_OK(name, result) {
          std::cout << *name << '\n';
          return 0;
        }
        return 1;
      });
    });
}

xpp::Promise<int> run() {
  return xpp::sql::SqlitePool::connect(":memory:")
    .then([](xpp::sql::Result<xpp::sql::SqlitePool> opened) {
      XPP_IF_OK(pool, opened) {
        return show_user(std::move(*pool));
      }
      return xpp::resolve(1);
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
```

`connect()` copies its argument. SQLite accepts a filename, a `file:` URI
or `:memory:`. Pass a libpq URI or connection string to `PgPool::connect()`,
for example `"dbname=app"`. `MySqlPool::connect()` takes
`mysql://[user[:password]@]host[:port]/database`. Percent-encode delimiters
in credentials, bracket IPv6 addresses and append `?socket=/path` to use a
Unix socket.

## Bind parameters

Each query runs once. It copies SQL and bound data as you supply them.
The consumer's runtime starts execution on the first poll.

Use `bind(value)` for placeholders already in the SQL. Bind numbered slots
once each in numeric order. With `.bind(10).bind(20)`, PostgreSQL's
`SELECT $2, $1, $2` and SQLite's `SELECT ?2, ?1, ?2` both return `20, 10, 20`.
SQLite treats `$2` as a name and assigns its slot on first use. MySQL uses
one `?` per value, from left to right.

Use `push_bind(value)` to generate the next placeholder for the target
driver and bind its value. Reserve `push()` for trusted SQL. The builder leaves
literals, comments and PostgreSQL operators such as `?` intact. Mixing
`bind()` and `push_bind()` returns `ErrorKind::InvalidArgument`.

## Read rows

`execute()`, `fetch_one()`, `fetch_optional()` and `fetch_all()` return
`Promise<sql::Result<T>>`. For writes, `execute()` discards any returned
rows and reports the affected count through `ExecuteResult::rows_affected()`.

- `query(sql)` decodes each row into an owned `Row`. Both `row.get<int>(0)` and
  `row.get<int>("id")` return `sql::Result<int>`. Indices start at zero.
  A name must match exactly one column, including case.
- `query_scalar<T>(sql)` reads the first column as `T`.
- `query_as<T>(sql)` matches columns to [Serde](serde/) fields by
  name. Use SQL aliases or `XPP_FIELD_RENAME` for different names.
  Missing fields require a default or a skip rule, even for `Option<T>`.

`fetch_one()` and `fetch_optional()` decode the first row and drain the
remaining results. Use `LIMIT 1` to limit the work at the database. With
no rows, `fetch_one()` returns `ErrorKind::NoRows` and `fetch_optional()`
returns `Ok(None)`. `fetch_all()` collects every row in a `Vec<T>` and
fails on the first error.

### Column types

Bind UTF-8 text with `String`, `Str` or a C string and binary data with
`Bytes` or `Span<const uint8_t>`. Read text into `String` and blobs into
`Bytes`. Bind `nullptr`, `xpp::none` or an empty `Option<T>` for SQL `NULL`.
Only `Option<T>` accepts a null column. For
`query_scalar<Option<String>>(...).fetch_optional(pool)`, `Ok(None)` means
no row, `Ok(Some(None))` means a null column and `Ok(Some(Some("")))` means
an empty string.

Bind signed and unsigned integers up to 64 bits. Read them into any integer
type that fits the value. A `bool` accepts a boolean or the integers 0 and 1.
Floating-point parameters use finite `double` values. Read real columns into
floating-point types. A type mismatch or overflow returns `ErrorKind::Decode`
on read.

- SQLite stores integers as signed 64-bit values. Unsigned arguments above
  `INT64_MAX` fail with `ErrorKind::Encode`.
- PostgreSQL binds unsigned integers as `NUMERIC`. It returns nonnegative
  integer `NUMERIC` values that fit in `uint64_t` as unsigned integers and
  preserves other `NUMERIC` values as text. Use `BYTEA` for bytes.
- MySQL preserves exact decimals and temporal values as text. Use `BLOB`
  for bytes.

## Stream rows in C++20

Pass any of the three pools to this coroutine. It prints users in ID order
and keeps only the current row.

```cpp
#include <iostream>

#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/serde/macros.h>
#include <xpp/sql.h>
#include <xpp/string.h>

#if XPP_HAS_COROUTINES
struct User {
  int         id;
  xpp::String name;
};
XPP_SERDE(User, (id), (name))

template <class DB>
xpp::Promise<xpp::sql::Result<void>> print_users(xpp::sql::Pool<DB> pool, int first_id) {
  auto rows = xpp::sql::query_as<User>("SELECT name, id FROM users WHERE id >= ")
                .push_bind(first_id)
                .push(" ORDER BY id")
                .fetch(pool);
  for (;;) {
    auto next = co_await rows.next_result();
    if (!next) co_return xpp::err(next.unwrap_err());
    XPP_IF_SOME(user, *next) {
      std::cout << user->id << " " << user->name << '\n';
    } else {
      co_return xpp::ok;
    }
  }
}
#endif
```

`fetch()` returns a [`Stream<sql::Result<T>>`](stream.md). Pull one row at
a time. Each value owns its data and survives later pulls. `next_result()`
delivers `Ok(Some(row))`, `Ok(None)` at EOF or one `Err` followed by EOF.
Check every pull, since the database or decoder can fail after several rows.

A paused stream holds its connection. Dropping a pending pull lets the
next pull resume. To abandon the cursor, drop the stream and all outstanding
pulls. Finish the stream before requesting another connection from a
one-connection pool.

## Connections, transactions and shutdown

Pool copies share limits across runtime workers. By default, `connect()`
opens one connection on first poll. The pool allows ten connections and
256 queued callers. A plain SQLite `:memory:` pool defaults to one connection
unless you explicitly request more. Set `min_connections(0)` to open lazily and
`max_connections(n)` to cap the pool. A full queue returns
`ErrorKind::PoolFull`. Set `max_waiters(0)` to fail immediately when all
connections are busy. Waiters acquire in first-poll order. `min_connections`
sets the initial count. The pool replaces discarded sessions on demand.

By default, each connection caches up to 32 prepared statements. Set
`statement_cache_capacity(0)` to disable caching. `max_row_bytes(n)` limits
the combined text and blob bytes in one row. The default is 8 MiB.
Exceeding it returns `ErrorKind::RowTooLarge`.

The default `prefetch_rows(1)` requests rows individually. With libpq 17 or
later, `prefetch_rows(16)` lets PostgreSQL deliver up to 16 rows in one
native result. The stream still yields one owned row per pull. Larger
batches can delay the first row and keep more driver memory live. The byte
limit applies to each decoded row. Older libpq versions, MySQL and SQLite
continue to read one row at a time.

Use `pool.acquire()` for session state such as a temporary table. The lease
lasts until you drop the move-only `Connection` and its queries finish.
Overlapping commands on one connection or transaction return `ErrorKind::Busy`.
Drain a cursor to EOF before reusing its lease. Abandoning a running query
can invalidate the lease (`ErrorKind::ConnectionClosed`).

`pool.with_transaction(fn)` begins a transaction on first poll. The callback
can take a `const Transaction<DB> &` and return a `Promise<sql::Result<T>>`.
Use the reference for queries within the callback and its returned promise.
The pool owns the transaction until the operation finishes.

- On `Ok(value)` or `Ok()`, the pool commits and returns the callback result
  after the database acknowledges the commit. A commit error reaches the caller
  in place of the value.
- On `Err(error)`, the pool attempts rollback and returns the original error.
  Dropping the operation while the callback is pending triggers rollback or
  session cleanup before reuse.
- Once the driver has sent the commit, cancellation can leave the outcome
  unknown. Check the stored state before retrying a write.

For manual control, `pool.begin()` reserves one session for a move-only
`Transaction`. Check the result, pass `*tx` to each query and keep the
transaction alive. A query
first polled after the transaction ends returns `ErrorKind::TransactionClosed`.
Await `tx->commit()` or `tx->rollback()` and check the result. If a cursor
is still active, finish it and retry the call that returned `Busy`.

Dropping an open transaction triggers rollback during cleanup or closes
the session. Replacing a session loses its temporary tables and private
SQLite in-memory data. A healthy session retains driver settings and temporary
objects across borrows. Restore settings you change before releasing the
lease. Use the transaction API for transaction control. MySQL sessions
with autocommit disabled are discarded.

Calling `pool.close()` immediately stops admission on all copies and wakes
queued callers with `ErrorKind::PoolClosed`. Its promise waits for outstanding
leases and cleanup. Release connections, transactions and cursors before
waiting. Dropping the last pool owner starts shutdown without waiting.

## Errors, timeouts and cancellation

SQL operations report errors through `sql::Result<T>`. Inspect `kind()` and
`message()` on the error. `code()` and `sqlstate()` carry native diagnostics
when available. Use [`.into_result()`](promise/error.md#handle-a-runtime-failure)
to handle runtime cancellation or submission failure in the outer result.

`acquire_timeout(ms)` covers queueing and opening a connection.
`query_timeout(ms)` covers one command, including time between row pulls.
Both default to 30 seconds. Override the command budget with `.timeout(ms)`
on a query. All three require positive values. The runtime checks deadlines
while polling, so a paused stream can keep its lease past the deadline.

Dropping a queued acquisition removes the waiter. Once a command starts,
the pool holds its slot through cleanup, even if the caller receives
`ErrorKind::Timeout` or drops the promise.

- SQLite runs on workers. The driver requests interruption with
  `sqlite3_interrupt` and can reset the session for reuse.
- PostgreSQL runs libpq connection steps on workers and waits for socket
  readiness on the current event loop. Queries use nonblocking sends and
  incremental reads. When a caller abandons a query, the driver closes the
  session. With libpq 17 or later it first tries to cancel an active query
  for up to 100 ms.
- MySQL runs prepared statements and unbuffered reads on workers. An active
  connector call runs to completion before cleanup. At connection time, the
  driver sets read and write timeouts from the pool's default command budget,
  rounded up to seconds. A query-specific timeout limits the caller's wait.

A write can take effect after the caller stops waiting. If the SQL timeout
expires while waiting for commit acknowledgement, the result is
`ErrorKind::CommitUnknown`. Check the stored state before retrying.

## Trace queries

Build with `X_TRACING=ON` and enable
[distributed tracing](tracing.md#distributed-tracing). The first poll starts
a `sql.query` client span under the current span. For example, an HTTP handler
passes its incoming trace ID and sampling decision to the database call.

| Attribute | Meaning |
| --- | --- |
| `db.system.name` | `postgresql`, `sqlite` or `mysql` |
| `db.pool.wait_ns` | Pool admission time, including opening a new session when needed |
| `db.first_row_ns` | Time from execution start until the driver delivers its first row |
| `db.execution_ns` | Time from execution start through completion, including pauses between pulls |
| `db.response.returned_rows` | Rows delivered by the driver, including rows drained after the first |
| `error.type` | A stable error category such as `timeout` or `decode` |

An unfinished cursor can outlive its caller during asynchronous cleanup.
The `sql.cleanup` span records `db.cleanup_ns` and `db.connection.reused`.
SQL spans omit statement text, parameters, connection strings and driver
diagnostics. Flight Recorder identifies the client role as `sql.client`.
