/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "sqlite.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include <x/base/atomic.h>
#include <x/base/list.h>
#include <x/base/time.h>
#include <x/sql/error_private.h>

XDEF_STRUCT(CachedStatement) {
  xList         link;
  sqlite3_stmt *stmt;
  char          sql[];
};

XDEF_STRUCT(SqliteSession) {
  sqlite3           *db;
  sqlite3_stmt      *stmt;
  const xSqlRequest *request;
  xSqlField         *fields;
  int                field_capacity;
  sqlite3_int64      changes_before;
  xList              cache;
  size_t             cache_size;
  bool               cached; /* The cache owns stmt until eviction or destruction. */
  uint64_t           start_ns;
  int                interrupted;
};

static void trim_cache(SqliteSession *s, size_t capacity) {
  xList *node = s->cache.prev;
  while (s->cache_size > capacity) {
    CachedStatement *entry = xContainerOf(node, CachedStatement, link);
    node                   = node->prev;
    xListDel(&entry->link);
    sqlite3_finalize(entry->stmt);
    free(entry);
    --s->cache_size;
  }
}

static void abort_write(SqliteSession *s) {
  /* Resetting or finalizing a suspended RETURNING can commit its implicit
   * transaction. Let the VM observe the interrupt before releasing it. */
  if (s->stmt && sqlite3_data_count(s->stmt) && !sqlite3_stmt_readonly(s->stmt)) {
    sqlite3_interrupt(s->db);
    sqlite3_step(s->stmt);
  }
}

static void sqlite_destroy(xSqlSession session) {
  SqliteSession *s = session;
  if (!s) return;
  abort_write(s);
  if (!s->cached) sqlite3_finalize(s->stmt);
  trim_cache(s, 0);
  sqlite3_close(s->db);
  free(s->fields);
  free(s);
}

static void sqlite_interrupt(xSqlSession session) {
  SqliteSession *s = session;
  if (!s) return;
  /* SQLite may have no VM running between prepare, bind and individual rows. */
  xAtomicStore(&s->interrupted, 1, xAtomicRelaxed);
  sqlite3_interrupt(s->db);
}

static uint64_t remaining_ms(SqliteSession *s) {
  if (!s->request || !s->request->timeout_ms) return UINT64_MAX;
  uint64_t elapsed = (xMonoNs() - s->start_ns) / 1000000;
  return elapsed < s->request->timeout_ms ? s->request->timeout_ms - elapsed : 0;
}

static int progress(void *arg) {
  SqliteSession *s = arg;
  return xAtomicLoad(&s->interrupted, xAtomicRelaxed) || !remaining_ms(s);
}

static int busy(void *arg, int attempts) {
  SqliteSession *s = arg;
  /* sqlite3_busy_timeout can sleep for the entire budget despite sqlite3_interrupt. */
  if (!s->request || !s->request->timeout_ms || xAtomicLoad(&s->interrupted, xAtomicRelaxed))
    return 0;
  uint64_t left = remaining_ms(s);
  if (!left) return 0;
  int delay = attempts < 10 ? attempts + 1 : 10;
  sqlite3_sleep(left < (uint64_t)delay ? (int)left : delay);
  return !progress(s);
}

static xSqlStep db_error(SqliteSession *s, xSqlReply *reply, int code) {
  int           primary = code & 0xff;
  xSqlErrorKind kind    = xSqlError_Database;
  if (primary == SQLITE_NOMEM) kind = xSqlError_OutOfMemory;
  if (primary == SQLITE_IOERR && s->request->op == xSqlOp_Commit) kind = xSqlError_CommitUnknown;
  if (primary == SQLITE_INTERRUPT || (primary == SQLITE_BUSY && progress(s))) {
    kind = xAtomicLoad(&s->interrupted, xAtomicRelaxed) ? xSqlError_Cancelled : xSqlError_Timeout;
  }
  /* SQLite supplies extended result codes and no SQLSTATE. Copy before reset. */
  return sql_error(reply, kind, code, NULL, sqlite3_errmsg(s->db));
}

static xSqlStep sqlite_connect(xSqlSession *session, const xSqlRequest *request, xSqlReply *reply) {
  if (!sqlite3_threadsafe())
    return sql_error(reply, xSqlError_Unsupported, 0, NULL, "Thread-safe SQLite required");
  if (!request || request->op != xSqlOp_Connect || !request->url)
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Expected a SQLite filename");

  SqliteSession *s = calloc(1, sizeof(*s));
  if (!s)
    return sql_error(reply, xSqlError_OutOfMemory, SQLITE_NOMEM, NULL,
                     sqlite3_errstr(SQLITE_NOMEM));
  xListInit(&s->cache);
  int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX;
  int rc    = sqlite3_open_v2(request->url, &s->db, flags, NULL);
  if (rc == SQLITE_OK) rc = sqlite3_extended_result_codes(s->db, 1);
  if (rc != SQLITE_OK) {
    if (s->db) rc = sqlite3_extended_errcode(s->db);
    sql_error(reply, rc == SQLITE_NOMEM ? xSqlError_OutOfMemory : xSqlError_Connect, rc, NULL,
              s->db ? sqlite3_errmsg(s->db) : sqlite3_errstr(rc));
    sqlite_destroy(s);
    return xSqlStep_Error;
  }
  sqlite3_progress_handler(s->db, 1000, progress, s);
  *session        = s;
  reply->reusable = true;
  return xSqlStep_Done;
}

static const char *skip_trivia(const char *p, bool separators) {
  for (;;) {
    p += strspn(p, separators ? " \t\r\n\f;" : " \t\r\n\f");
    if (p[0] == '-' && p[1] == '-') {
      p += strcspn(p, "\n");
    } else if (p[0] == '/' && p[1] == '*') {
      const char *end = strstr(p + 2, "*/");
      if (!end) return p + strlen(p);
      p = end + 2;
    } else if (!strncmp(p, "\xef\xbb\xbf", 3)) {
      p += 3;
    } else {
      return p;
    }
  }
}

/* Some PRAGMAs change connection settings during prepare, before SQLite
 * returns the tail. Check their boundary and arity before preparing them. */
static bool valid_pragma(const char *sql, size_t count) {
  const char *p = skip_trivia(sql, true);
  if (sqlite3_strnicmp(p, "pragma", 6)) return true;
  if (count) return false;
  p += 6;
  for (;;) {
    p = skip_trivia(p, false);
    if (!*p || *p == ';') return !*skip_trivia(p, true);
    if (strchr("'\"[`", *p)) {
      p = strchr(p + 1, *p == '[' ? ']' : *p);
      if (!p) return false;
    }
    ++p;
  }
}

static xSqlStep prepare(SqliteSession *s, xSqlReply *reply) {
  const char *sql      = s->request->sql;
  size_t      capacity = s->request->cache_capacity;
  trim_cache(s, capacity);
  xList *node;
  xListForEach(node, &s->cache) {
    CachedStatement *entry = xContainerOf(node, CachedStatement, link);
    if (strcmp(sql, entry->sql)) continue;
    xListDel(node);
    xListAddHead(&s->cache, node);
    s->stmt   = entry->stmt;
    s->cached = true;
    return xSqlStep_Done;
  }

  if (!valid_pragma(sql, s->request->count))
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL,
                     "Expected one PRAGMA without parameters");

  const char *tail;
  int         rc = sqlite3_prepare_v2(s->db, sql, -1, &s->stmt, &tail);
  if (rc != SQLITE_OK) return db_error(s, reply, rc);
  if (!s->stmt || *skip_trivia(tail, true))
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Expected one SQLite statement");

  if (capacity) {
    /* sqlite3_sql omits trailing comments. Keep the entire validated key. */
    size_t           length = strlen(sql) + 1;
    CachedStatement *entry  = malloc(sizeof(*entry) + length);
    if (entry) {
      memcpy(entry->sql, sql, length);
      entry->stmt = s->stmt;
      xListAddHead(&s->cache, &entry->link);
      ++s->cache_size;
      s->cached = true;
      trim_cache(s, capacity);
    }
  }
  return xSqlStep_Done;
}

static int bind_value(sqlite3_stmt *stmt, int index, const xSqlValue *v) {
  switch (v->type) {
  case xSqlType_Null:
    return sqlite3_bind_null(stmt, index);
  case xSqlType_Bool:
    return sqlite3_bind_int(stmt, index, v->as.boolean);
  case xSqlType_Int:
    return sqlite3_bind_int64(stmt, index, v->as.integer);
  case xSqlType_UInt:
    if (v->as.uinteger > INT64_MAX) return SQLITE_RANGE;
    return sqlite3_bind_int64(stmt, index, (sqlite3_int64)v->as.uinteger);
  case xSqlType_Real:
    if (isnan(v->as.real)) return SQLITE_MISMATCH; /* SQLite turns NaN into NULL. */
    return sqlite3_bind_double(stmt, index, v->as.real);
  case xSqlType_Text:
  case xSqlType_Blob: {
    if (v->size > INT_MAX) return SQLITE_TOOBIG;
    if (v->size && !v->as.data) return SQLITE_MISMATCH;
    /* The caller keeps the request alive until clear_bindings or finalize. */
    const void *data = v->size ? v->as.data : "";
    if (v->type == xSqlType_Blob)
      return sqlite3_bind_blob(stmt, index, data, (int)v->size, SQLITE_STATIC);
    return sqlite3_bind_text(stmt, index, data, (int)v->size, SQLITE_STATIC);
  }
  default:
    return SQLITE_MISMATCH;
  }
}

static xSqlValue integer_value(sqlite3_stmt *stmt, int index) {
  int64_t     n    = sqlite3_column_int64(stmt, index);
  const char *type = sqlite3_column_decltype(stmt, index);
  if (type && (n == 0 || n == 1) &&
      (!sqlite3_stricmp(type, "BOOL") || !sqlite3_stricmp(type, "BOOLEAN")))
    return (xSqlValue){.type = xSqlType_Bool, .as.boolean = n != 0};
  if (type && n >= 0 &&
      (!sqlite3_stricmp(type, "UNSIGNED") || !sqlite3_strnicmp(type, "UNSIGNED ", 9)))
    return (xSqlValue){.type = xSqlType_UInt, .as.uinteger = (uint64_t)n};
  return (xSqlValue){.type = xSqlType_Int, .as.integer = n};
}

static xSqlStep read_row(SqliteSession *s, xSqlReply *reply) {
  sqlite3_stmt *stmt  = s->stmt;
  int           count = sqlite3_column_count(stmt);
  if (count > s->field_capacity) {
    xSqlField *fields = realloc(s->fields, sizeof(*fields) * (size_t)count);
    if (!fields) goto nomem;
    s->fields         = fields;
    s->field_capacity = count;
  }
  size_t left = s->request->max_row_bytes;
  for (int i = 0; i < count; ++i) {
    xSqlField *field = &s->fields[i];
    field->name      = sqlite3_column_name(stmt, i);
    if (!field->name) goto nomem;
    int       type = sqlite3_column_type(stmt, i);
    xSqlValue v    = {0};
    switch (type) {
    case SQLITE_NULL:
      v.type = xSqlType_Null;
      break;
    case SQLITE_INTEGER:
      v = integer_value(stmt, i);
      break;
    case SQLITE_FLOAT:
      v.type    = xSqlType_Real;
      v.as.real = sqlite3_column_double(stmt, i);
      break;
    case SQLITE_BLOB:
    case SQLITE_TEXT:
      /* Check the budget before column_blob materializes a zeroblob. */
      v.type = type == SQLITE_BLOB ? xSqlType_Blob : xSqlType_Text;
      v.size = (size_t)sqlite3_column_bytes(stmt, i);
      if (v.size > left)
        return sql_error(reply, xSqlError_RowTooLarge, SQLITE_TOOBIG, NULL,
                         "SQLite row exceeds max_row_bytes");
      left -= v.size;
      if (!v.size) {
        if (sqlite3_errcode(s->db) == SQLITE_NOMEM) goto nomem;
        v.as.data = ""; /* SQLite returns NULL for a zero-length BLOB. */
      } else {
        v.as.data =
          type == SQLITE_BLOB ? sqlite3_column_blob(stmt, i) : sqlite3_column_text(stmt, i);
        if (!v.as.data) goto nomem;
      }
      break;
    }
    field->value = v;
  }
  reply->fields = s->fields;
  reply->count  = (size_t)count;
  return xSqlStep_Row;
nomem:
  return sql_error(reply, xSqlError_OutOfMemory, SQLITE_NOMEM, NULL, sqlite3_errstr(SQLITE_NOMEM));
}

static xSqlStep transaction(SqliteSession *s, xSqlReply *reply) {
  static const char *const commands[] = {
    [xSqlOp_Begin]    = "BEGIN",
    [xSqlOp_Commit]   = "COMMIT",
    [xSqlOp_Rollback] = "ROLLBACK",
  };
  xSqlOp op = s->request->op;
  if (op < xSqlOp_Begin || op > xSqlOp_Rollback || s->request->count)
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Invalid SQLite operation");
  int rc = sqlite3_exec(s->db, commands[op], NULL, NULL, NULL);
  return rc == SQLITE_OK ? xSqlStep_Done : db_error(s, reply, rc);
}

static xSqlStep execute(SqliteSession *s, const xSqlRequest *request, xSqlReply *reply) {
  if ((request && s->stmt) || (!request && !s->stmt))
    return sql_error(reply, xSqlError_Protocol, SQLITE_MISUSE, NULL, "Invalid SQLite continuation");
  if (request) {
    s->request  = request;
    s->start_ns = xMonoNs();
    /* A previous PRAGMA busy_timeout may have replaced our handler. */
    int rc = sqlite3_busy_handler(s->db, busy, s);
    if (rc != SQLITE_OK) return db_error(s, reply, rc);
    if (request->op != xSqlOp_Query) return transaction(s, reply);
    if (!request->sql || (request->count && !request->params))
      return sql_error(reply, xSqlError_InvalidArgument, 0, NULL,
                       "Missing SQLite SQL or parameters");
    if (prepare(s, reply) == xSqlStep_Error) return xSqlStep_Error;
    int count = sqlite3_bind_parameter_count(s->stmt);
    if (request->count != (size_t)count)
      return sql_error(reply, xSqlError_InvalidArgument, SQLITE_RANGE, NULL,
                       "SQLite parameter count mismatch");
    for (int i = 0; i < count; ++i) {
      rc = bind_value(s->stmt, i + 1, &request->params[i]);
      if (rc == SQLITE_NOMEM) return db_error(s, reply, rc);
      if (rc != SQLITE_OK)
        return sql_error(reply, xSqlError_Encode, rc, NULL,
                         rc == SQLITE_RANGE ? "Unsigned value exceeds SQLite INTEGER range"
                                            : sqlite3_errstr(rc));
    }
    s->changes_before = sqlite3_total_changes64(s->db);
  }

  if (progress(s)) {
    bool cancelled = xAtomicLoad(&s->interrupted, xAtomicRelaxed);
    return sql_error(reply, cancelled ? xSqlError_Cancelled : xSqlError_Timeout, SQLITE_INTERRUPT,
                     NULL, cancelled ? "SQLite query interrupted" : "SQLite query timed out");
  }
  int rc = sqlite3_step(s->stmt);
  if (rc == SQLITE_ROW) return read_row(s, reply);
  if (rc != SQLITE_DONE) return db_error(s, reply, rc);
  /* changes64 retains the previous DML count across SELECT and DDL. */
  if (sqlite3_total_changes64(s->db) != s->changes_before)
    reply->affected = (uint64_t)sqlite3_changes64(s->db);
  return xSqlStep_Done;
}

static xSqlStep sqlite_step(xSqlSession *session, const xSqlRequest *request, xSqlReply *reply) {
  SqliteSession *s      = *session;
  reply->reusable       = false;
  reply->in_transaction = false;
  if (!s) return sqlite_connect(session, request, reply);

  xSqlStep result = execute(s, request, reply);
  if (result == xSqlStep_Row) return result;
  if (s->stmt) {
    if (result == xSqlStep_Error) abort_write(s);
    int rc = sqlite3_reset(s->stmt);
    if (rc != SQLITE_OK && result != xSqlStep_Error) result = db_error(s, reply, rc);
    rc = sqlite3_clear_bindings(s->stmt);
    if (rc != SQLITE_OK) {
      if (result != xSqlStep_Error) result = db_error(s, reply, rc);
      if (s->cached) trim_cache(s, 0);
    }
    if (!s->cached) sqlite3_finalize(s->stmt);
    s->stmt   = NULL;
    s->cached = false;
  }
  s->request = NULL;
  /* An interrupt may arrive just before a worker enters its first step.
   * Clear it only when retiring this command or resetting the session. */
  xAtomicStore(&s->interrupted, 0, xAtomicRelaxed);
  reply->in_transaction = !sqlite3_get_autocommit(s->db);

  int code        = reply->error.code & 0xff;
  reply->reusable = code != SQLITE_IOERR && code != SQLITE_CORRUPT && code != SQLITE_NOTADB &&
                    code != SQLITE_MISUSE && code != SQLITE_PROTOCOL && code != SQLITE_INTERNAL;
  return result;
}

static bool sqlite_reset(xSqlSession session) {
  SqliteSession *s = session;
  if (s->stmt) {
    abort_write(s);
    sqlite3_reset(s->stmt);
    if (sqlite3_clear_bindings(s->stmt) != SQLITE_OK) return false;
    if (!s->cached) sqlite3_finalize(s->stmt);
    s->stmt   = NULL;
    s->cached = false;
  }
  s->request = NULL;
  xAtomicStore(&s->interrupted, 0, xAtomicRelaxed);
  if (sqlite3_get_autocommit(s->db)) return true;
  return sqlite3_exec(s->db, "ROLLBACK", NULL, NULL, NULL) == SQLITE_OK &&
         sqlite3_get_autocommit(s->db);
}

XCAPI(const xSqlDriver *) xSqliteDriver(void) {
  static const xSqlDriver driver = {"sqlite",         true,           sqlite_step,
                                    sqlite_interrupt, sqlite_destroy, sqlite_reset};
  return &driver;
}
