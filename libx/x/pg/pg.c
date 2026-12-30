/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "pg.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libpq-fe.h>

#include <x/base/list.h>
#include <x/sql/error_private.h>

/* Built-in type OIDs are part of the wire protocol. */
enum {
  PG_BOOL    = 16,
  PG_BYTEA   = 17,
  PG_INT8    = 20,
  PG_INT2    = 21,
  PG_INT4    = 23,
  PG_TEXT    = 25,
  PG_OID     = 26,
  PG_FLOAT4  = 700,
  PG_FLOAT8  = 701,
  PG_NUMERIC = 1700
};

typedef struct {
  size_t       capacity;
  Oid         *types;
  const char **values;
  int         *lengths;
  int         *formats;
  char (*numbers)[21];
} pg_params_t;

typedef struct {
  xList  node;
  char   name[32];
  char  *sql;
  size_t count;
  bool   stale;
  Oid    types[];
} pg_statement_t;

typedef enum {
  PG_IDLE,
  PG_CONNECT,
  PG_CLOSE,
  PG_PREPARE,
  PG_EXECUTE
} pg_phase_t;

typedef struct {
  PGconn            *conn;
  const xSqlRequest *request;
  pg_phase_t         phase;
  pg_params_t        params;
  xList              cache;
  size_t             cached;
  uint64_t           next_id;
  pg_statement_t    *statement;
  bool               flushing;
  bool               saw_row;
  bool               skip_rows;
  xSqlError          row_error;
  PGresult          *terminal;
  PGresult          *row;
  int                row_index;
  xSqlField         *fields;
} pg_session_t;

static void free_params(pg_params_t *p) {
  free(p->types);
  free(p->values);
  free(p->lengths);
  free(p->formats);
  free(p->numbers);
  p->capacity = 0;
}

static xSqlStep bind_params(pg_params_t *p, const xSqlRequest *req, xSqlReply *reply) {
  size_t count = req->count;
  if (count > UINT16_MAX || (count && !req->params))
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Invalid PostgreSQL parameters");
  if (count > p->capacity) {
    free_params(p);
    p->types   = malloc(count * sizeof(*p->types));
    p->values  = malloc(count * sizeof(*p->values));
    p->lengths = malloc(count * sizeof(*p->lengths));
    p->formats = malloc(count * sizeof(*p->formats));
    p->numbers = malloc(count * sizeof(*p->numbers));
    if (!p->types || !p->values || !p->lengths || !p->formats || !p->numbers)
      return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Allocating PostgreSQL parameters");
    p->capacity = count;
  }
  for (size_t i = 0; i < count; ++i) {
    const xSqlValue *v = &req->params[i];
    p->formats[i]      = 0;
    p->lengths[i]      = 0;
    p->values[i]       = p->numbers[i];
    switch (v->type) {
    case xSqlType_Null:
      p->types[i]  = InvalidOid;
      p->values[i] = NULL;
      break;
    case xSqlType_Bool:
      p->types[i]  = PG_BOOL;
      p->values[i] = v->as.boolean ? "t" : "f";
      break;
    case xSqlType_Int:
      p->types[i] = PG_INT8;
      snprintf(p->numbers[i], sizeof(p->numbers[i]), "%" PRId64, v->as.integer);
      break;
    case xSqlType_UInt:
      p->types[i] = PG_NUMERIC;
      snprintf(p->numbers[i], sizeof(p->numbers[i]), "%" PRIu64, v->as.uinteger);
      break;
    case xSqlType_Real: {
      /* Binary float8 avoids the process locale's decimal separator. */
      uint64_t bits;
      memcpy(&bits, &v->as.real, sizeof(bits));
      for (int j = 7; j >= 0; --j) {
        p->numbers[i][j] = (char)(bits & 0xff);
        bits >>= 8;
      }
      p->types[i]   = PG_FLOAT8;
      p->formats[i] = 1;
      p->lengths[i] = 8;
      break;
    }
    case xSqlType_Text:
    case xSqlType_Blob:
      if (v->size > INT_MAX || (v->size && !v->as.data))
        return sql_error(reply, xSqlError_Encode, 0, NULL, "Invalid PostgreSQL parameter size");
      if (v->type == xSqlType_Text && v->size && memchr(v->as.data, 0, v->size))
        return sql_error(reply, xSqlError_Encode, 0, NULL, "PostgreSQL text cannot contain NUL");
      p->types[i]   = v->type == xSqlType_Blob ? PG_BYTEA : PG_TEXT;
      p->formats[i] = 1;
      p->lengths[i] = (int)v->size;
      p->values[i]  = v->size ? v->as.data : "";
      break;
    default:
      return sql_error(reply, xSqlError_Encode, 0, NULL, "Unknown PostgreSQL parameter type");
    }
  }
  return xSqlStep_Done;
}

static bool parse_real(const char *text, double *value) {
  char *end;
  *value = strtod(text, &end);
  if (end != text && !*end) return true;
  if (*end != '.') return false;

  /* PostgreSQL emits a dot even when strtod expects a different separator. */
  char local[64];
  int  n = snprintf(local, sizeof(local), "%.*s%s%s", (int)(end - text), text,
                    localeconv()->decimal_point, end + 1);
  if (n < 0 || (size_t)n >= sizeof(local)) return false;
  *value = strtod(local, &end);
  return end != local && !*end;
}

static xSqlStep decode_value(PGresult *row, int index, int column, xSqlValue *v, size_t *left,
                             xSqlReply *reply) {
  if (PQgetisnull(row, index, column)) return xSqlStep_Done;
  const char *text   = PQgetvalue(row, index, column);
  size_t      length = (size_t)PQgetlength(row, index, column);
  char       *end;
  switch (PQftype(row, column)) {
  case PG_BOOL:
    if (length != 1 || (*text != 't' && *text != 'f')) break;
    v->type       = xSqlType_Bool;
    v->as.boolean = *text == 't';
    return xSqlStep_Done;
  case PG_INT2:
  case PG_INT4:
  case PG_INT8:
    errno         = 0;
    v->type       = xSqlType_Int;
    v->as.integer = strtoll(text, &end, 10);
    if (!errno && end != text && !*end) return xSqlStep_Done;
    break;
  case PG_FLOAT4:
  case PG_FLOAT8:
    v->type = xSqlType_Real;
    if (parse_real(text, &v->as.real)) return xSqlStep_Done;
    break;
  case PG_BYTEA:
    /* Both hex and escape output cost at most four characters per byte. */
    if (length / 4 > *left) goto too_large;
    v->type    = xSqlType_Blob;
    v->as.data = PQunescapeBytea((const unsigned char *)text, &v->size);
    if (!v->as.data)
      return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Decoding PostgreSQL bytea");
    if (v->size > *left) goto too_large;
    *left -= v->size;
    return xSqlStep_Done;
  case PG_OID:
  case PG_NUMERIC:
    if (length <= 20 && *text >= '0' && *text <= '9') {
      errno          = 0;
      v->as.uinteger = strtoull(text, &end, 10);
      if (!errno && !*end) {
        v->type = xSqlType_UInt;
        return xSqlStep_Done;
      }
    }
    /* Preserve arbitrary precision decimals as text. */
    /* fall through */
  default:
    if (length > *left) goto too_large;
    v->type    = xSqlType_Text;
    v->as.data = text;
    v->size    = length;
    *left -= length;
    return xSqlStep_Done;
  }
  return sql_error(reply, xSqlError_Decode, 0, NULL, "Invalid PostgreSQL scalar");
too_large:
  return sql_error(reply, xSqlError_RowTooLarge, 0, NULL, "PostgreSQL row exceeds max_row_bytes");
}

static void release_blobs(pg_session_t *s) {
  int count = s->fields ? PQnfields(s->row) : 0;
  for (int i = 0; i < count; ++i) {
    xSqlValue *v = &s->fields[i].value;
    if (v->type == xSqlType_Blob) PQfreemem((void *)v->as.data);
  }
}

static void release_row(pg_session_t *s) {
  if (!s->row) return;
  release_blobs(s);
  PQclear(s->row);
  s->row       = NULL;
  s->row_index = 0;
  s->fields    = NULL;
}

static xSqlStep decode_row(pg_session_t *s, xSqlReply *reply) {
  PGresult *row   = s->row;
  int       count = PQnfields(row);
  size_t    bytes = (size_t)count * sizeof(xSqlField);
  /* Reuse one field array for a whole chunk. The result owns names and
   * text, but each decoded bytea belongs to the current row only. */
  if (s->fields)
    release_blobs(s);
  else
    s->fields = PQresultAlloc(row, bytes);
  if (!s->fields && count)
    return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Allocating PostgreSQL row");
  if (count) memset(s->fields, 0, bytes);
  size_t left = s->request->max_row_bytes;
  for (int i = 0; i < count; ++i) {
    s->fields[i].name = PQfname(row, i);
    if (decode_value(row, s->row_index, i, &s->fields[i].value, &left, reply) == xSqlStep_Error)
      return xSqlStep_Error;
  }
  reply->fields = s->fields;
  reply->count  = (size_t)count;
  return xSqlStep_Row;
}

static void forget_statement(pg_session_t *s, pg_statement_t *stmt) {
  if (s->statement == stmt) s->statement = NULL;
  xListDel(&stmt->node);
  --s->cached;
  free(stmt);
}

static void clear_cache(pg_session_t *s) {
  xList *node, *next;
  xListForEachSafe(node, next, &s->cache) {
    forget_statement(s, xContainerOf(node, pg_statement_t, node));
  }
}

#if defined(LIBPQ_HAS_ASYNC_CANCEL) && defined(LIBPQ_HAS_SOCKET_POLL)
/* The cleanup worker owns both sockets. Bound the whole cancellation exchange
 * to 100 ms, then disconnect even if the server never acknowledges it. */
static void cancel_active(PGconn *conn) {
  pg_usec_time_t deadline = PQgetCurrentTimeUSec() + 100000;
  PGcancelConn  *cancel   = PQcancelCreate(conn);
  if (!cancel) return;
  if (PQcancelStart(cancel)) {
    PostgresPollingStatusType status = PGRES_POLLING_WRITING;
    while (PQgetCurrentTimeUSec() < deadline) {
      bool read  = status == PGRES_POLLING_READING;
      bool write = status == PGRES_POLLING_WRITING;
      if (!read && !write) break;
      int fd = PQcancelSocket(cancel);
      if (fd < 0 || PQsocketPoll(fd, read, write, deadline) <= 0) break;
      status = PQcancelPoll(cancel);
    }
  }
  PQcancelFinish(cancel);
}
#endif

static void pg_destroy(xSqlSession session) {
  pg_session_t *s = session;
  if (!s) return;
#if defined(LIBPQ_HAS_ASYNC_CANCEL) && defined(LIBPQ_HAS_SOCKET_POLL)
  if (s->conn && s->phase != PG_CONNECT && PQtransactionStatus(s->conn) == PQTRANS_ACTIVE)
    cancel_active(s->conn);
#endif
  release_row(s);
  PQclear(s->terminal);
  clear_cache(s);
  free_params(&s->params);
  PQfinish(s->conn);
  free(s);
}

static xSqlStep result_error(pg_session_t *s, PGresult *result, xSqlReply *reply) {
  const char *state   = PQresultErrorField(result, PG_DIAG_SQLSTATE);
  const char *message = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
  if (!message) message = PQresultErrorMessage(result);
  xSqlErrorKind kind = state ? xSqlError_Database : xSqlError_Protocol;
  if (s->request->op == xSqlOp_Commit &&
      (!state || !strncmp(state, "08", 2) || !strcmp(state, "40003")))
    kind = xSqlError_CommitUnknown;
  return sql_error(reply, kind, (int)PQresultStatus(result), state, message);
}

static xSqlStep connection_error(pg_session_t *s, xSqlReply *reply) {
  /* The server can send a diagnostic and disconnect before ReadyForQuery. */
  if (s->terminal && PQresultStatus(s->terminal) == PGRES_FATAL_ERROR)
    return result_error(s, s->terminal, reply);
  xSqlErrorKind kind = xSqlError_Protocol;
  if (s->request->op == xSqlOp_Connect) kind = xSqlError_Connect;
  if (s->request->op == xSqlOp_Commit) kind = xSqlError_CommitUnknown;
  return sql_error(reply, kind, (int)PQstatus(s->conn), NULL, PQerrorMessage(s->conn));
}

static xSqlStep wait_socket(pg_session_t *s, xEventMask events, xSqlReply *reply) {
  reply->fd = PQsocket(s->conn);
  if (reply->fd < 0) return connection_error(s, reply);
  reply->events = events;
  return xSqlStep_Wait;
}

/* Keep libpq's default notice handler from writing to stderr on the loop. */
static void ignore_notice(void *arg, const PGresult *notice) {
  (void)arg;
  (void)notice;
}

static xSqlStep connect_step(pg_session_t *s, xSqlReply *reply) {
  if (!s->conn) {
    if (!PQisthreadsafe())
      return sql_error(reply, xSqlError_Unsupported, 0, NULL, "Thread-safe libpq required");
    s->conn = PQconnectStart(s->request->url);
    if (!s->conn)
      return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Allocating PostgreSQL connection");
    if (PQstatus(s->conn) == CONNECTION_BAD) return connection_error(s, reply);
    PQsetNoticeReceiver(s->conn, ignore_notice, NULL);
    /* libpq specifies write readiness before the first PQconnectPoll. */
    return wait_socket(s, xEvent_Write, reply);
  }
  for (;;) {
    switch (PQconnectPoll(s->conn)) {
    case PGRES_POLLING_ACTIVE:
      continue;
    case PGRES_POLLING_READING:
      return wait_socket(s, xEvent_Read, reply);
    case PGRES_POLLING_WRITING:
      return wait_socket(s, xEvent_Write, reply);
    case PGRES_POLLING_OK:
      if (PQsetnonblocking(s->conn, 1) != 0) return connection_error(s, reply);
      s->phase = PG_IDLE;
      return xSqlStep_Done;
    case PGRES_POLLING_FAILED:
    default:
      return connection_error(s, reply);
    }
  }
}

static int enable_stream(pg_session_t *s) {
#ifdef LIBPQ_HAS_CHUNK_MODE
  size_t rows = s->request->prefetch_rows;
  if (rows > 1 && rows <= INT_MAX) return PQsetChunkedRowsMode(s->conn, (int)rows);
#endif
  return PQsetSingleRowMode(s->conn);
}

static xSqlStep send_command(pg_session_t *s, pg_phase_t phase, const char *sql, xSqlReply *reply) {
  const pg_params_t *p     = &s->params;
  int                count = (int)s->request->count;
  int                sent;
  s->phase = phase;
#ifdef LIBPQ_HAS_PIPELINING
  if (PQpipelineStatus(s->conn) != PQ_PIPELINE_OFF)
    return sql_error(reply, xSqlError_Protocol, 0, NULL, "Unexpected PostgreSQL pipeline mode");
#endif
  if (phase == PG_CLOSE) {
#ifdef LIBPQ_HAS_CLOSE_PREPARED
    sent = PQsendClosePrepared(s->conn, s->statement->name);
#else
    char close_sql[48];
    snprintf(close_sql, sizeof(close_sql), "DEALLOCATE %s", s->statement->name);
    sent = PQsendQueryParams(s->conn, close_sql, 0, NULL, NULL, NULL, NULL, 0);
#endif
  } else if (phase == PG_PREPARE) {
    sent = PQsendPrepare(s->conn, s->statement->name, sql, count, p->types);
  } else if (s->statement) {
    sent =
      PQsendQueryPrepared(s->conn, s->statement->name, count, p->values, p->lengths, p->formats, 0);
  } else {
    /* The extended protocol enforces one statement even without parameters. */
    sent = PQsendQueryParams(s->conn, sql, count, p->types, p->values, p->lengths, p->formats, 0);
  }
  if (!sent) return connection_error(s, reply);
  if (phase == PG_EXECUTE && s->request->op == xSqlOp_Query && !enable_stream(s))
    return sql_error(reply, xSqlError_Protocol, 0, NULL, "Cannot enable PostgreSQL row mode");
  s->flushing = true;
  return xSqlStep_Done;
}

/* The cache owns each entry from prepare submission through eviction. The
 * parameter OIDs are part of the key because a prepared plan fixes them. */
static pg_statement_t *find_statement(pg_session_t *s) {
  const xSqlRequest *req        = s->request;
  size_t             types_size = req->count * sizeof(Oid);
  xList             *node;
  xListForEach(node, &s->cache) {
    pg_statement_t *stmt = xContainerOf(node, pg_statement_t, node);
    if (stmt->stale || stmt->count != req->count || strcmp(stmt->sql, req->sql) != 0) continue;
    if (types_size && memcmp(stmt->types, s->params.types, types_size) != 0) continue;
    xListDel(node);
    xListAddHead(&s->cache, node);
    return stmt;
  }
  return NULL;
}

static xSqlStep send_query(pg_session_t *s, xSqlReply *reply) {
  const xSqlRequest *req = s->request;
  if (s->cached) {
    if (s->cached <= req->cache_capacity) {
      s->statement = find_statement(s);
      if (s->statement) return send_command(s, PG_EXECUTE, NULL, reply);
    }
    pg_statement_t *oldest = xContainerOf(s->cache.prev, pg_statement_t, node);
    if (oldest->stale || s->cached >= req->cache_capacity) {
      s->statement = oldest;
      return send_command(s, PG_CLOSE, NULL, reply);
    }
  }
  if (!req->cache_capacity) return send_command(s, PG_EXECUTE, req->sql, reply);

  size_t types_size = req->count * sizeof(Oid);
  size_t length     = strlen(req->sql) + 1;
  if (length > INT_MAX)
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "PostgreSQL statement too long");
  pg_statement_t *stmt = malloc(sizeof(*stmt) + types_size + length);
  if (!stmt)
    return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Allocating PostgreSQL statement");
  snprintf(stmt->name, sizeof(stmt->name), "xpg_%" PRIu64, ++s->next_id);
  stmt->count = req->count;
  stmt->stale = false;
  if (types_size) memcpy(stmt->types, s->params.types, types_size);
  stmt->sql = (char *)(stmt->types + stmt->count);
  memcpy(stmt->sql, req->sql, length);
  xListAddHead(&s->cache, &stmt->node);
  ++s->cached;
  s->statement = stmt;
  return send_command(s, PG_PREPARE, req->sql, reply);
}

static xSqlStep start_command(pg_session_t *s, xSqlReply *reply) {
  const xSqlRequest *req = s->request;
  s->statement           = NULL;
  s->saw_row             = false;
  s->skip_rows           = false;
  if (req->op == xSqlOp_Query && req->sql) {
    if (bind_params(&s->params, req, reply) == xSqlStep_Error) return xSqlStep_Error;
    return send_query(s, reply);
  }
  if (!req->count) {
    switch (req->op) {
    case xSqlOp_Begin:
      return send_command(s, PG_EXECUTE, "BEGIN", reply);
    case xSqlOp_Commit:
      return send_command(s, PG_EXECUTE, "COMMIT", reply);
    case xSqlOp_Rollback:
      return send_command(s, PG_EXECUTE, "ROLLBACK", reply);
    }
  }
  return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Invalid PostgreSQL request");
}

/* Only advance to another command after PQgetResult has returned NULL. */
static xSqlStep complete_command(pg_session_t *s, PGresult *result, xSqlReply *reply) {
  ExecStatusType status = PQresultStatus(result);
  pg_phase_t     phase  = s->phase;
  if (status == PGRES_FATAL_ERROR) {
    /* A libpq failure without a server diagnostic leaves the outcome unknown. */
    const char *state = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    if (!state) return result_error(s, result, reply);
    s->phase     = PG_IDLE;
    bool missing = strcmp(state, "26000") == 0;
    if (phase == PG_PREPARE) {
      forget_statement(s, s->statement);
    } else if (phase == PG_CLOSE && missing) {
      forget_statement(s, s->statement);
      if (PQtransactionStatus(s->conn) == PQTRANS_IDLE) return send_query(s, reply);
    } else if (s->statement && (missing || strcmp(state, "0A000") == 0)) {
      /* A missing statement or changed result type needs a fresh plan.
       * Retire it on the next miss, without replaying this execution. */
      s->statement->stale = true;
      xListDel(&s->statement->node);
      xListAddTail(&s->cache, &s->statement->node);
    }
    return result_error(s, result, reply);
  }
  s->phase = PG_IDLE;
  if (status == PGRES_EMPTY_QUERY)
    return sql_error(reply, xSqlError_InvalidArgument, (int)status, NULL, "Empty PostgreSQL query");
  if (phase == PG_CLOSE) {
    forget_statement(s, s->statement);
    return send_query(s, reply);
  }
  if (phase == PG_PREPARE) return send_command(s, PG_EXECUTE, NULL, reply);

  const char *tag = PQcmdStatus(result);
  if (strcmp(tag, "DEALLOCATE ALL") == 0 || strcmp(tag, "DISCARD ALL") == 0) clear_cache(s);
  if (s->request->op == xSqlOp_Commit && strcmp(tag, "ROLLBACK") == 0)
    return sql_error(reply, xSqlError_Database, (int)status, NULL,
                     "PostgreSQL rolled back the transaction");
  if (s->skip_rows) {
    reply->error = s->row_error;
    return xSqlStep_Error;
  }
  reply->affected = strtoull(PQcmdTuples(result), NULL, 10);
  return xSqlStep_Done;
}

static xSqlStep drive_command(pg_session_t *s, xSqlReply *reply) {
  bool          consumed = false;
  xSqlErrorKind unexpected =
    s->request->op == xSqlOp_Commit ? xSqlError_CommitUnknown : xSqlError_Protocol;
  for (;;) {
    if (s->row) {
      if (decode_row(s, reply) == xSqlStep_Row) return xSqlStep_Row;
      s->row_error = reply->error;
      s->skip_rows = true;
      release_row(s);
    }
    if (s->flushing) {
      int pending = PQflush(s->conn);
      if (pending < 0) return connection_error(s, reply);
      if (pending) {
        /* The server may need us to read before it can accept more data. */
        if (!PQconsumeInput(s->conn)) return connection_error(s, reply);
        return wait_socket(s, xEvent_Read | xEvent_Write, reply);
      }
      s->flushing = false;
    }
    /* Deliver buffered rows first. PQgetResult can block unless !PQisBusy. */
    if (PQisBusy(s->conn)) {
      /* A discarded stream must yield even if the server keeps producing rows. */
      if (consumed) return wait_socket(s, xEvent_Read, reply);
      if (!PQconsumeInput(s->conn)) return connection_error(s, reply);
      consumed = true;
      if (PQisBusy(s->conn)) return wait_socket(s, xEvent_Read, reply);
    }
    PGresult *result = PQgetResult(s->conn);
    if (!result) {
      if (!s->terminal)
        return sql_error(reply, unexpected, 0, NULL, "Missing PostgreSQL command result");
      PGresult *terminal = s->terminal;
      s->terminal        = NULL;
      xSqlStep step      = complete_command(s, terminal, reply);
      PQclear(terminal);
      if (step == xSqlStep_Error || s->phase == PG_IDLE) return step;
      continue;
    }
    ExecStatusType status = PQresultStatus(result);
    bool           query  = s->phase == PG_EXECUTE && s->request->op == xSqlOp_Query;
    bool           rows   = status == PGRES_SINGLE_TUPLE && PQntuples(result) == 1;
#ifdef LIBPQ_HAS_CHUNK_MODE
    if (status == PGRES_TUPLES_CHUNK)
      rows = PQntuples(result) > 0 && (size_t)PQntuples(result) <= s->request->prefetch_rows;
#endif
    if (!s->terminal && query && rows) {
      s->saw_row = true;
      if (s->skip_rows)
        PQclear(result);
      else
        s->row = result;
      continue;
    }
    if (!s->terminal && (status == PGRES_FATAL_ERROR ||
                         (status == PGRES_COMMAND_OK && !s->saw_row && PQntuples(result) == 0) ||
                         (status == PGRES_TUPLES_OK && query && PQntuples(result) == 0) ||
                         (status == PGRES_EMPTY_QUERY && query && !s->saw_row))) {
      s->terminal = result;
      continue;
    }
    /* COPY, pipeline results, partial batches and extra results cannot be reused. */
    if (status == PGRES_BAD_RESPONSE) {
      xSqlStep step = result_error(s, result, reply);
      PQclear(result);
      return step;
    }
    PQclear(result);
    if (status == PGRES_COPY_IN || status == PGRES_COPY_OUT || status == PGRES_COPY_BOTH)
      return sql_error(reply, xSqlError_Unsupported, (int)status, NULL,
                       "PostgreSQL COPY is unsupported");
    return sql_error(reply, unexpected, (int)status, NULL, "Unexpected PostgreSQL result");
  }
}

static xSqlStep pg_step(xSqlSession *session, const xSqlRequest *request, xSqlReply *reply) {
  pg_session_t *s = *session;
  if (!s) {
    reply->reusable       = false;
    reply->in_transaction = false;
    if (!request || request->op != xSqlOp_Connect || !request->url)
      return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Expected PostgreSQL connection");
    s = calloc(1, sizeof(*s));
    if (!s)
      return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "Allocating PostgreSQL session");
    xListInit(&s->cache);
    s->phase = PG_CONNECT;
    *session = s;
  }
  if (s->row && ++s->row_index == PQntuples(s->row)) release_row(s);
  xSqlStep step;
  if ((request && s->request) || (!request && !s->request)) {
    step = sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Invalid PostgreSQL continuation");
  } else {
    if (request) s->request = request;
    if (s->phase == PG_CONNECT) {
      step = connect_step(s, reply);
    } else if (request && start_command(s, reply) == xSqlStep_Error) {
      step = xSqlStep_Error;
    } else {
      step = drive_command(s, reply);
    }
  }
  if (step == xSqlStep_Wait || step == xSqlStep_Row) return step;

  PGTransactionStatusType tx = s->conn ? PQtransactionStatus(s->conn) : PQTRANS_UNKNOWN;
  reply->in_transaction      = tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR;
  reply->reusable = s->phase == PG_IDLE && (tx == PQTRANS_IDLE || reply->in_transaction) &&
                    PQstatus(s->conn) == CONNECTION_OK;
  if (step == xSqlStep_Done && !reply->reusable) step = connection_error(s, reply);
  s->request = NULL;
  return step;
}

XCAPI(const xSqlDriver *) xPgDriver(void) {
  static const xSqlDriver driver = {"postgresql", false, pg_step, NULL, pg_destroy, NULL};
  return &driver;
}
