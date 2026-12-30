/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "mysql.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <errmsg.h>
#include <limits.h>
#include <mysql.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/hex.h>
#include <x/base/thread.h>
#include <x/sql/error_private.h>

XDEF_STRUCT(Statement) {
  Statement  *next;
  MYSQL_STMT *handle;
  char        sql[];
};

XDEF_STRUCT(Session) {
  MYSQL      *mysql;
  Statement  *cache;
  size_t      capacity;
  Statement  *active;
  MYSQL_RES  *metadata;
  MYSQL_BIND *bindings;
  xSqlField  *fields;
  char       *data;
  size_t      allocated;
  size_t      max_row_bytes;
};

XDEF_STRUCT(Address) {
  char    *user;
  char    *password;
  char    *host;
  unsigned port;
  char    *database;
  char    *socket;
};

static xOnce library_once = X_ONCE_INIT;
static bool  library_ready;

static void init_library(void) {
  /* The process can have other sessions and other users of the connector. */
  library_ready = mysql_library_init(0, NULL, NULL) == 0 && mysql_thread_safe();
}

static xSqlStep no_memory(xSqlReply *reply) {
  return sql_error(reply, xSqlError_OutOfMemory, 0, NULL, "MySQL allocation failed");
}

static xSqlStep native_error(Session *s, xSqlReply *reply, xSqlErrorKind kind) {
  /* A late server error during an unbuffered fetch can live on MYSQL alone. */
  MYSQL_STMT *stmt = s->active ? s->active->handle : NULL;
  unsigned    code = stmt ? mysql_stmt_errno(stmt) : 0;
  if (!code) {
    stmt = NULL;
    code = mysql_errno(s->mysql);
  }
  const char *state   = stmt ? mysql_stmt_sqlstate(stmt) : mysql_sqlstate(s->mysql);
  const char *message = stmt ? mysql_stmt_error(stmt) : mysql_error(s->mysql);

  /* A client/transport failure leaves the outcome and protocol state unknown. */
  bool client_error =
    !code || (code >= CR_MIN_ERROR && code <= CR_MAX_ERROR) || !strncmp(state, "08", 2);
#ifdef CER_MIN_ERROR
  if (code >= CER_MIN_ERROR && code <= CER_MAX_ERROR) client_error = true;
#endif
  if (kind == xSqlError_CommitUnknown && !client_error) kind = xSqlError_Database;
  reply->reusable = kind == xSqlError_Database && !client_error;
  if (kind == xSqlError_Connect) message = "MySQL connection failed";
  if (!message || !*message) message = "MySQL operation failed";
  return sql_error(reply, kind, (int)code, code ? state : NULL, message);
}

static bool decode(char *part) {
  char *out = part;
  while (*part) {
    uint8_t c = (uint8_t)*part++;
    if (c == '%') {
      size_t one = 1;
      if (!part[0] || !part[1] || xHexDecode(part, 2, &c, &one) || !c) return false;
      part += 2;
    } else if (c <= ' ' || c == 127) {
      return false;
    }
    *out++ = (char)c;
  }
  *out = '\0';
  return true;
}

/* Split before decoding so escaped delimiters remain part of their component. */
static char *split(char *text, char delimiter) {
  char *p = strchr(text, delimiter);
  if (p) *p++ = '\0';
  return p;
}

static const char *parse_address(char *url, Address *addr) {
  if (strncmp(url, "mysql://", 8) || strchr(url, '#')) return "Invalid MySQL URL";
  char *host  = url + 8;
  char *query = split(host, '?');
  if (query) {
    if (strncmp(query, "socket=", 7) || strchr(query, '&')) return "Expected ?socket=/path";
    addr->socket = query + 7;
    if (!decode(addr->socket) || *addr->socket != '/') return "Invalid MySQL socket path";
  }
  addr->database = split(host, '/');
  if (!addr->database || !*addr->database || !decode(addr->database) || strchr(addr->database, '/'))
    return "Expected one MySQL database name";

  char *after_user = split(host, '@');
  if (after_user) {
    addr->user     = host;
    host           = after_user;
    addr->password = split(addr->user, ':');
    if (!*addr->user || !decode(addr->user) || (addr->password && !decode(addr->password)))
      return "Invalid MySQL credentials";
  }

  char *port;
  if (*host == '[') {
    unsigned char ip[16];
    host++;
    char *suffix = split(host, ']');
    if (!suffix || (*suffix && *suffix != ':') || !decode(host) ||
        inet_pton(AF_INET6, host, ip) != 1)
      return "Invalid MySQL IPv6 address";
    port = *suffix ? suffix + 1 : NULL;
  } else {
    port = split(host, ':');
    if ((!*host && !addr->socket) || !decode(host) || strpbrk(host, "[]:/@?#\\ \t\r\n"))
      return "Invalid MySQL host";
  }
  addr->host = addr->socket ? "localhost" : host;
  if (port) {
    for (; *port; ++port) {
      if (*port < '0' || *port > '9') return "Invalid MySQL port";
      addr->port = addr->port * 10 + (unsigned)(*port - '0');
      if (addr->port > 65535) return "Invalid MySQL port";
    }
    if (!addr->port) return "Invalid MySQL port";
  }
  return NULL;
}

static unsigned timeout_seconds(uint64_t ms) {
  uint64_t seconds = ms / 1000 + (ms % 1000 != 0);
  return seconds > INT_MAX / 1000 ? INT_MAX / 1000 : (unsigned)seconds;
}

static xSqlStep connect_session(xSqlSession *session, const xSqlRequest *request,
                                xSqlReply *reply) {
  if (!request->url)
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Missing MySQL URL");
  size_t size = strlen(request->url) + 1;
  char  *url  = malloc(size);
  if (!url) return no_memory(reply);
  Address addr = {0};
  memcpy(url, request->url, size);
  const char *error = parse_address(url, &addr);
  if (error) {
    free(url);
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, error);
  }

  Session *s = calloc(1, sizeof(*s));
  if (!s || !(s->mysql = mysql_init(NULL))) {
    free(s);
    free(url);
    return no_memory(reply);
  }
  s->capacity       = request->cache_capacity;
  MYSQL   *mysql    = s->mysql;
  unsigned protocol = addr.socket ? MYSQL_PROTOCOL_SOCKET : MYSQL_PROTOCOL_TCP;
  /* Set these before connect. Changing options later can leave live I/O unaffected. */
  unsigned timeout    = timeout_seconds(request->timeout_ms);
  unsigned io_timeout = request->io_timeout_ms ? timeout_seconds(request->io_timeout_ms) : timeout;
  if (mysql_options(mysql, MYSQL_OPT_PROTOCOL, &protocol) ||
      mysql_options(mysql, MYSQL_SET_CHARSET_NAME, "utf8mb4") ||
      mysql_options(mysql, MYSQL_OPT_CONNECT_TIMEOUT, &timeout) ||
      mysql_options(mysql, MYSQL_OPT_READ_TIMEOUT, &io_timeout) ||
      mysql_options(mysql, MYSQL_OPT_WRITE_TIMEOUT, &io_timeout) ||
      !mysql_real_connect(mysql, addr.host, addr.user, addr.password, addr.database, addr.port,
                          addr.socket, 0)) {
    native_error(s, reply, xSqlError_Connect);
    mysql_close(mysql);
    free(s);
    free(url);
    return xSqlStep_Error;
  }
  free(url);
  *session        = s;
  reply->reusable = true;
  return xSqlStep_Done;
}

static bool close_statement(Statement *entry) {
  bool ok = !mysql_stmt_close(entry->handle);
  free(entry);
  return ok;
}

/* Take the matching statement out of the MRU list until the stream ends.
 * On a miss evict the tail before preparing another statement on the server. */
static xSqlStep prepare(Session *s, const char *sql, xSqlReply *reply) {
  size_t length = strlen(sql);
  if (length > ULONG_MAX || length >= SIZE_MAX - sizeof(Statement))
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "MySQL statement too long");

  Statement **slot  = &s->cache;
  size_t      count = 0;
  while (*slot) {
    Statement *entry = *slot;
    if (!strcmp(sql, entry->sql)) {
      *slot     = entry->next;
      s->active = entry;
      return xSqlStep_Done;
    }
    if (++count == s->capacity) {
      *slot = NULL;
      if (!close_statement(entry)) return native_error(s, reply, xSqlError_Protocol);
      break;
    }
    slot = &entry->next;
  }

  Statement *entry = malloc(sizeof(*entry) + (s->capacity ? length + 1 : 0));
  if (!entry) return no_memory(reply);
  entry->handle = mysql_stmt_init(s->mysql);
  if (!entry->handle) {
    free(entry);
    return no_memory(reply);
  }
  s->active = entry;
  if (mysql_stmt_prepare(entry->handle, sql, (unsigned long)length))
    return native_error(s, reply, xSqlError_Database);
  if (s->capacity) memcpy(entry->sql, sql, length + 1);
  return xSqlStep_Done;
}

static bool bind_param(MYSQL_BIND *bind, const xSqlValue *value) {
  bind->buffer = (void *)&value->as;
  switch (value->type) {
  case xSqlType_Null:
    bind->buffer_type = MYSQL_TYPE_NULL;
    break;
  case xSqlType_Bool:
    bind->buffer_type = MYSQL_TYPE_TINY;
    break;
  case xSqlType_Int:
  case xSqlType_UInt:
    bind->buffer_type = MYSQL_TYPE_LONGLONG;
    bind->is_unsigned = value->type == xSqlType_UInt;
    break;
  case xSqlType_Real:
    bind->buffer_type = MYSQL_TYPE_DOUBLE;
    break;
  case xSqlType_Text:
  case xSqlType_Blob:
    if (value->size > ULONG_MAX || (value->size && !value->as.data)) return false;
    bind->buffer_type   = value->type == xSqlType_Text ? MYSQL_TYPE_STRING : MYSQL_TYPE_BLOB;
    bind->buffer        = (void *)(value->size ? value->as.data : "");
    bind->buffer_length = (unsigned long)value->size;
    bind->length        = &bind->buffer_length;
    break;
  default:
    return false;
  }
  return true;
}

static xSqlStep execute(Session *s, const xSqlRequest *request, xSqlReply *reply) {
  MYSQL_STMT *stmt  = s->active->handle;
  size_t      count = request->count;
  if (mysql_stmt_param_count(stmt) != count || (count && !request->params))
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "MySQL parameter count mismatch");

  MYSQL_BIND *params = NULL;
  if (count) {
    params = calloc(count, sizeof(*params));
    if (!params) return no_memory(reply);
    for (size_t i = 0; i < count; ++i) {
      if (!bind_param(&params[i], &request->params[i])) {
        free(params);
        return sql_error(reply, xSqlError_Encode, 0, NULL, "Invalid MySQL parameter");
      }
    }
  }
#if !defined(LIBMARIADB) && MYSQL_VERSION_ID >= 80300
  bool failed = count && mysql_stmt_bind_named_param(stmt, params, (unsigned)count, NULL);
#else
  bool failed = count && mysql_stmt_bind_param(stmt, params);
#endif
  if (!failed) failed = mysql_stmt_execute(stmt) != 0;
  free(params);
  if (failed) return native_error(s, reply, xSqlError_Database);
  return xSqlStep_Done;
}

static void bind_field(MYSQL_BIND *bind, xSqlField *field, const MYSQL_FIELD *column) {
  field->name   = column->name;
  bind->length  = &bind->length_value;
  bind->is_null = &bind->is_null_value;
  bind->error   = &bind->error_value;
  bind->buffer  = &field->value.as;
  switch (column->type) {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
  case MYSQL_TYPE_YEAR:
    bind->buffer_type = MYSQL_TYPE_LONGLONG;
    bind->is_unsigned = (column->flags & UNSIGNED_FLAG) != 0;
    return;
  case MYSQL_TYPE_FLOAT:
  case MYSQL_TYPE_DOUBLE:
    bind->buffer_type = MYSQL_TYPE_DOUBLE;
    return;
  case MYSQL_TYPE_BIT:
    if (column->length == 1) {
      bind->buffer_type   = MYSQL_TYPE_BLOB;
      bind->buffer_length = 1;
      return;
    }
    /* fall through */
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VAR_STRING:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_GEOMETRY:
    /* TEXT and BLOB share type codes. Charset 63 denotes binary data. */
    bind->buffer_type = column->charsetnr == 63 ? MYSQL_TYPE_BLOB : MYSQL_TYPE_STRING;
    break;
  default:
    /* Preserve exact decimals and temporal values as text. */
    bind->buffer_type = MYSQL_TYPE_STRING;
    break;
  }
  /* Probe variable sizes without allocating the columns' declared maxima. */
  bind->buffer = NULL;
}

static xSqlStep fetch_row(Session *s, xSqlReply *reply) {
  MYSQL_STMT *stmt   = s->active->handle;
  int         result = mysql_stmt_fetch(stmt);
  if (result == MYSQL_NO_DATA) {
    reply->reusable = true;
    return xSqlStep_Done;
  }
  if (result && result != MYSQL_DATA_TRUNCATED) return native_error(s, reply, xSqlError_Database);

  unsigned     count   = mysql_num_fields(s->metadata);
  MYSQL_FIELD *columns = mysql_fetch_fields(s->metadata);
  size_t       bytes   = 0;
  for (unsigned i = 0; i < count; ++i) {
    MYSQL_BIND        *bind   = &s->bindings[i];
    xSqlValue         *value  = &s->fields[i].value;
    const MYSQL_FIELD *column = &columns[i];
    value->size               = 0;
    if (*bind->is_null) {
      value->type = xSqlType_Null;
    } else if (!bind->buffer) {
      if (*bind->length > s->max_row_bytes - bytes)
        return sql_error(reply, xSqlError_RowTooLarge, 0, NULL, "MySQL row exceeds byte limit");
      value->type    = bind->buffer_type == MYSQL_TYPE_BLOB ? xSqlType_Blob : xSqlType_Text;
      value->size    = *bind->length;
      value->as.data = "";
      bytes += value->size;
    } else if (*bind->error) {
      return sql_error(reply, xSqlError_Decode, 0, NULL, "Truncated MySQL scalar");
    } else if (bind->buffer_type == MYSQL_TYPE_DOUBLE) {
      value->type = xSqlType_Real;
    } else if (column->type == MYSQL_TYPE_BIT) {
      value->type = xSqlType_Bool;
    } else if (column->type == MYSQL_TYPE_TINY &&
               (column->length == 1 || !column->org_name_length) && value->as.uinteger <= 1) {
      /* BOOL is TINYINT(1). A projected boolean parameter has no declared width. */
      value->type       = xSqlType_Bool;
      value->as.boolean = value->as.uinteger != 0;
    } else {
      value->type = bind->is_unsigned ? xSqlType_UInt : xSqlType_Int;
    }
  }

  if (bytes > s->allocated) {
    char *data = realloc(s->data, bytes);
    if (!data) return no_memory(reply);
    s->data      = data;
    s->allocated = bytes;
  }
  char *out = s->data;
  for (unsigned i = 0; bytes && i < count; ++i) {
    xSqlValue *value = &s->fields[i].value;
    if (!value->size) continue;
    MYSQL_BIND bind    = s->bindings[i];
    bind.buffer        = out;
    bind.buffer_length = (unsigned long)value->size;
    *bind.error        = 0;
    if (mysql_stmt_fetch_column(stmt, &bind, i, 0)) return native_error(s, reply, xSqlError_Decode);
    if (*bind.error || *bind.length != value->size)
      return sql_error(reply, xSqlError_Decode, 0, NULL, "Truncated MySQL column");
    value->as.data = out;
    out += value->size;
    bytes -= value->size;
  }
  reply->fields = s->fields;
  reply->count  = count;
  return xSqlStep_Row;
}

static xSqlStep start_result(Session *s, size_t max_row_bytes, xSqlReply *reply) {
  MYSQL_STMT *stmt  = s->active->handle;
  unsigned    count = mysql_stmt_field_count(stmt);
  if (!count) {
    reply->affected = mysql_stmt_affected_rows(stmt);
    return xSqlStep_Done;
  }

  /* Only EOF or a verified server error makes an unbuffered session reusable. */
  reply->reusable = false;
  s->metadata     = mysql_stmt_result_metadata(stmt);
  if (!s->metadata) return native_error(s, reply, xSqlError_Protocol);
  MYSQL_FIELD *columns = mysql_fetch_fields(s->metadata);
  if (!columns || mysql_num_fields(s->metadata) != count)
    return sql_error(reply, xSqlError_Protocol, 0, NULL, "Invalid MySQL result metadata");
  s->max_row_bytes = max_row_bytes;
  s->fields        = calloc(count, sizeof(*s->fields));
  s->bindings      = calloc(count, sizeof(*s->bindings));
  if (!s->fields || !s->bindings) return no_memory(reply);
  for (unsigned i = 0; i < count; ++i)
    bind_field(&s->bindings[i], &s->fields[i], &columns[i]);
  if (mysql_stmt_bind_result(stmt, s->bindings)) return native_error(s, reply, xSqlError_Decode);
  return fetch_row(s, reply);
}

static void free_row(Session *s) {
  if (!s->metadata) return;
  mysql_free_result(s->metadata);
  free(s->fields);
  free(s->bindings);
  free(s->data);
  s->metadata  = NULL;
  s->fields    = NULL;
  s->bindings  = NULL;
  s->data      = NULL;
  s->allocated = 0;
}

static xSqlStep finish_query(Session *s, xSqlStep step, xSqlReply *reply) {
  Statement *entry = s->active;
  if (step == xSqlStep_Done && mysql_more_results(s->mysql)) {
    reply->reusable = false;
    step = sql_error(reply, xSqlError_Unsupported, 0, NULL, "Multiple MySQL result sets");
  }
  if (step == xSqlStep_Done && s->metadata && mysql_stmt_free_result(entry->handle))
    step = native_error(s, reply, xSqlError_Protocol);
  if (step == xSqlStep_Done && s->capacity) {
    entry->next = s->cache;
    s->cache    = entry;
  } else if (!close_statement(entry)) {
    reply->reusable = false;
  }
  s->active = NULL;
  free_row(s);
  return step;
}

static xSqlStep run(Session *s, const xSqlRequest *request, xSqlReply *reply) {
  if (!request) {
    if (s->active) return fetch_row(s, reply);
    return sql_error(reply, xSqlError_Protocol, 0, NULL, "No active MySQL query");
  }
  if (s->active) return sql_error(reply, xSqlError_Protocol, 0, NULL, "MySQL query still active");
  switch (request->op) {
  case xSqlOp_Query:
    if (!request->sql)
      return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Missing statement");
    if (prepare(s, request->sql, reply) == xSqlStep_Error ||
        execute(s, request, reply) == xSqlStep_Error)
      return xSqlStep_Error;
    return start_result(s, request->max_row_bytes, reply);
  case xSqlOp_Begin:
    if (mysql_query(s->mysql, "START TRANSACTION"))
      return native_error(s, reply, xSqlError_Database);
    break;
  case xSqlOp_Commit:
    if (mysql_commit(s->mysql)) return native_error(s, reply, xSqlError_CommitUnknown);
    break;
  case xSqlOp_Rollback:
    if (mysql_rollback(s->mysql)) return native_error(s, reply, xSqlError_Database);
    break;
  default:
    return sql_error(reply, xSqlError_InvalidArgument, 0, NULL, "Invalid MySQL operation");
  }
  return xSqlStep_Done;
}

static xSqlStep step(xSqlSession *session, const xSqlRequest *request, xSqlReply *reply) {
  /* Consecutive steps and destruction may run on different pool threads. */
  xOnceCall(&library_once, init_library);
  bool     initialized = library_ready && mysql_thread_init() == 0;
  Session *s           = *session;
  xSqlStep result;
  reply->reusable = initialized && s && !s->active;
  if (!initialized) {
    result = sql_error(reply, xSqlError_Connect, 0, NULL, "MySQL client initialization failed");
  } else if (!s) {
    if (request && request->op == xSqlOp_Connect)
      result = connect_session(session, request, reply);
    else
      result = sql_error(reply, xSqlError_Protocol, 0, NULL, "Missing MySQL connection");
    s = *session;
  } else {
    result = run(s, request, reply);
    if (s->active && result != xSqlStep_Row) result = finish_query(s, result, reply);
    /* ERR packets lack status flags. Refresh them after copying the diagnostic,
     * including for statements that implicitly ended the transaction. */
    if (result == xSqlStep_Error && reply->reusable && reply->error.code &&
        mysql_query(s->mysql, "DO 0"))
      reply->reusable = false;
  }
  reply->in_transaction = s && (s->mysql->server_status & SERVER_STATUS_IN_TRANS) != 0;
  /* A session with autocommit off would enter an implicit transaction on
   * the next borrow, even when SERVER_STATUS_IN_TRANS is currently clear. */
  if (reply->reusable && !(s->mysql->server_status & SERVER_STATUS_AUTOCOMMIT)) {
    reply->reusable = false;
    if (result == xSqlStep_Done)
      result = sql_error(reply, xSqlError_Protocol, 0, NULL, "MySQL autocommit disabled");
  }
  if (initialized) mysql_thread_end();
  return result;
}

static void destroy(xSqlSession session) {
  Session *s = session;
  if (!s) return;
  bool initialized = mysql_thread_init() == 0;
  if (s->active) close_statement(s->active);
  free_row(s);
  while (s->cache) {
    Statement *entry = s->cache;
    s->cache         = entry->next;
    close_statement(entry);
  }
  mysql_close(s->mysql);
  free(s);
  if (initialized) mysql_thread_end();
}

XCAPI(const xSqlDriver *) xMysqlDriver(void) {
  static const xSqlDriver driver = {"mysql", true, step, NULL, destroy, NULL};
  return &driver;
}
