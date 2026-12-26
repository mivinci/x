/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * writer.c - Bounded asynchronous structured-output writer
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/thread.h>
#include <x/log/writer.h>

typedef enum WriterKind {
  Writer_Data,
  Writer_Flush,
  Writer_Close,
} WriterKind;

struct WriterItem {
  struct WriterItem *next;
  WriterKind         kind;
  size_t             size_bytes;
  void              *payload;
  xLogEncodeFunc     encode;
  xLogDropFunc       drop;
  xLogFlushFunc      done;
  void              *context;
};

struct xLogWriter_ {
  xMutex  mutex;
  xCond   cond;
  xThread thread;
  bool    thread_exited;

  FILE *fp;
  char *path;
  bool  use_stderr;

  size_t   max_records;
  size_t   max_bytes;
  size_t   reserve_records;
  size_t   reserve_bytes;
  size_t   rotate_bytes;
  unsigned rotate_files;
  size_t   written;

  bool json_array;
  bool array_has_element;
  bool array_dirty;

  struct WriterItem *head;
  struct WriterItem *tail;
  size_t             pending_records;
  size_t             pending_bytes;

  uint64_t accepted;
  uint64_t dropped;
  uint64_t errors;

  bool closed;
  bool file_closed;
  bool self_destroy;
  bool has_error;
  int  error;
};

#ifdef _MSC_VER
static __declspec(thread) struct xLogWriter_ *tl_writer;
#else
static __thread struct xLogWriter_ *tl_writer;
#endif

static int writer_normal_error(int err) {
  return err > 0 ? err : EIO;
}

static int writer_errno(void) {
  return writer_normal_error(errno);
}

static void writer_error(struct xLogWriter_ *w, int err) {
  xMutexLock(&w->mutex);
  if (!w->has_error) {
    w->has_error = true;
    w->error     = writer_normal_error(err);
  }
  if (w->errors != UINT64_MAX) w->errors++;
  xMutexUnlock(&w->mutex);
}

static int writer_error_value(struct xLogWriter_ *w) {
  return w->has_error ? w->error : 0;
}

static void writer_detach(struct xLogWriter_ *w) {
#ifdef _WIN32
  CloseHandle(w->thread);
#else
  (void)pthread_detach(w->thread);
#endif
}

static void writer_reap_self(struct xLogWriter_ *w) {
  writer_detach(w);
  free(w->path);
  xCondDestroy(&w->cond);
  xMutexDestroy(&w->mutex);
  free(w);
}

static int writer_rotate_name(char *buf, size_t cap, const char *path, unsigned index) {
  int len = snprintf(buf, cap, "%s.%u", path, index);
  return len >= 0 && (size_t)len < cap ? 0 : ENAMETOOLONG;
}

static int writer_rotate(struct xLogWriter_ *w) {
  if (!w->path || w->use_stderr || w->rotate_bytes == 0 || w->rotate_files == 0) return 0;
  if (!w->fp) return writer_error_value(w) ? writer_error_value(w) : EIO;

  size_t path_len = strlen(w->path);
  if (path_len > SIZE_MAX - 32) return ENAMETOOLONG;
  size_t cap      = path_len + 32;
  char  *old_path = malloc(cap);
  char  *new_path = malloc(cap);
  if (!old_path || !new_path) {
    free(old_path);
    free(new_path);
    return ENOMEM;
  }

  if (fflush(w->fp) != 0) {
    int err = writer_errno();
    free(old_path);
    free(new_path);
    return err;
  }
  if (fclose(w->fp) != 0) {
    int err = writer_errno();
    w->fp   = NULL;
    free(old_path);
    free(new_path);
    return err;
  }
  w->fp      = NULL;
  w->written = 0;

  int      err = 0;
  unsigned i;
  for (i = w->rotate_files; i > 0; i--) {
    int rc = writer_rotate_name(old_path, cap, w->path, i);
    if (rc != 0) {
      err = rc;
      break;
    }
    if (i == w->rotate_files) {
      if (remove(old_path) != 0 && errno != ENOENT) {
        err = writer_errno();
        break;
      }
      continue;
    }
    rc = writer_rotate_name(new_path, cap, w->path, i + 1);
    if (rc != 0) {
      err = rc;
      break;
    }
    if (rename(old_path, new_path) != 0 && errno != ENOENT) {
      err = writer_errno();
      break;
    }
  }
  if (err == 0) {
    int rc = writer_rotate_name(new_path, cap, w->path, 1);
    if (rc != 0) {
      err = rc;
    } else if (rename(w->path, new_path) != 0) {
      err = writer_errno();
    }
  }

  free(old_path);
  free(new_path);
  w->fp = fopen(w->path, "ab");
  if (!w->fp && err == 0) err = writer_errno();
  if (w->fp) {
    if (fseek(w->fp, 0, SEEK_END) == 0) {
      long pos   = ftell(w->fp);
      w->written = pos >= 0 ? (size_t)pos : 0;
    }
  }
  return err;
}

/*
 * File layout in JSON mode:
 *   - open writes "[]" then seeks to the final ']'.
 *   - each record overwrites that ']' (or appends after the previous comma)
 *     with its complete JSON object.
 *   - the consumer restores the closing ']' once per batch or barrier and
 *     seeks back one byte to it.
 * Thus a reader always sees a valid array between batches and at shutdown.
 */
static int writer_array_put(struct xLogWriter_ *w, const char *bytes, size_t len) {
  if (len == 0) return 0;
  if (w->array_has_element && fputc(',', w->fp) == EOF) return writer_errno();
  if (fwrite(bytes, 1, len, w->fp) != len) return writer_errno();
  w->array_has_element = true;
  w->array_dirty       = true;
  return 0;
}

static int writer_array_rest(struct xLogWriter_ *w) {
  if (!w->json_array || !w->fp || !w->array_dirty) return 0;
  if (fputc(']', w->fp) == EOF) return writer_errno();
  if (fseek(w->fp, -1, SEEK_CUR) != 0) return writer_errno();
  w->array_dirty = false;
  return 0;
}

static void writer_add_written(struct xLogWriter_ *w, size_t bytes) {
  if (w->written > SIZE_MAX - bytes)
    w->written = SIZE_MAX;
  else
    w->written += bytes;
}

static int writer_write_record(struct xLogWriter_ *w, const char *bytes, size_t len) {
  if (!w->fp) return EIO;
  if (w->json_array) return writer_array_put(w, bytes, len);
  if (len == SIZE_MAX) return EOVERFLOW;
  size_t record_len = len + 1;

  if (w->rotate_bytes != 0 && !w->use_stderr && w->written > 0 &&
      (w->written >= w->rotate_bytes || record_len > w->rotate_bytes - w->written)) {
    int err = writer_rotate(w);
    if (err != 0) return err;
    if (!w->fp) return EIO;
  }

  if (len != 0 && fwrite(bytes, 1, len, w->fp) != len) return writer_errno();
  if (fputc('\n', w->fp) == EOF) return writer_errno();
  writer_add_written(w, record_len);
  return 0;
}

static void writer_process_record(struct xLogWriter_ *w, struct WriterItem *item) {
  const char  *bytes      = NULL;
  size_t       len        = 0;
  int          err        = item->encode ? item->encode(item->payload, &bytes, &len) : 0;
  size_t       size_bytes = item->size_bytes;
  void        *payload    = item->payload;
  xLogDropFunc drop       = item->drop;
  if (err != 0) {
    writer_error(w, err);
  } else if (!bytes && len != 0) {
    writer_error(w, EIO);
  } else {
    int rc = writer_write_record(w, bytes, len);
    if (rc != 0) writer_error(w, rc);
  }

  if (drop) drop(payload);
  free(item);
  xMutexLock(&w->mutex);
  if (w->pending_records > 0) w->pending_records--;
  if (w->pending_bytes >= size_bytes)
    w->pending_bytes -= size_bytes;
  else
    w->pending_bytes = 0;
  xMutexUnlock(&w->mutex);
}

static int writer_close_file(struct xLogWriter_ *w) {
  if (w->file_closed) return writer_error_value(w);
  int err = 0;
  if (!w->fp) {
    w->file_closed = true;
    return writer_error_value(w);
  }

  if (w->json_array) err = writer_array_rest(w);
  if (fflush(w->fp) != 0 && err == 0) err = writer_errno();
  if (!w->use_stderr) {
    if (fclose(w->fp) != 0 && err == 0) err = writer_errno();
    w->fp = NULL;
  }
  if (err != 0) writer_error(w, err);
  w->file_closed = true;
  return err;
}

static void writer_finish_control(struct xLogWriter_ *w, struct WriterItem *item) {
  int err = 0;
  if (item->kind == Writer_Flush) {
    if (!w->file_closed) {
      if (w->json_array) err = writer_array_rest(w);
      if (err == 0 && w->fp && fflush(w->fp) != 0) err = writer_errno();
      if (err != 0) writer_error(w, err);
    }
  } else {
    writer_close_file(w);
  }

  xLogFlushFunc done;
  void         *context;
  int           result;
  done    = item->done;
  context = item->context;
  xMutexLock(&w->mutex);
  result = writer_error_value(w);
  xMutexUnlock(&w->mutex);
  free(item);
  if (done) done(context, result);
}

static void *writer_thread_main(void *arg) {
  struct xLogWriter_ *w = (struct xLogWriter_ *)arg;
  tl_writer             = w;

  for (;;) {
    xMutexLock(&w->mutex);
    while (!w->head && !w->closed) {
      xCondWait(&w->cond, &w->mutex);
    }
    struct WriterItem *head = w->head;
    w->head                 = NULL;
    w->tail                 = NULL;
    bool empty_and_closed   = head == NULL && w->closed;
    xMutexUnlock(&w->mutex);

    if (head) {
      struct WriterItem *item = head;
      while (item) {
        struct WriterItem *next = item->next;
        if (item->kind == Writer_Data)
          writer_process_record(w, item);
        else
          writer_finish_control(w, item);
        item = next;
      }
      if (w->json_array) {
        int err = writer_array_rest(w);
        if (err != 0) writer_error(w, err);
      }
      continue;
    }

    if (empty_and_closed) {
      writer_close_file(w);
      xMutexLock(&w->mutex);
      if (w->head) {
        xMutexUnlock(&w->mutex);
        continue;
      }
      w->thread_exited  = true;
      bool self_destroy = w->self_destroy;
      xMutexUnlock(&w->mutex);
      if (self_destroy) writer_reap_self(w);
      return NULL;
    }
  }
}

int xLogWriterOpen(const xLogWriterOptions *options, xLogWriter *out) {
  if (out) *out = NULL;
  if (!options || !out) return EINVAL;
  if (options->max_records == 0 || options->max_bytes == 0) return EINVAL;
  if (options->reserve_records > options->max_records ||
      options->reserve_bytes > options->max_bytes)
    return EINVAL;
  if ((options->rotate_bytes == 0) != (options->rotate_files == 0)) return EINVAL;
  if (options->json_array &&
      (options->path == NULL || options->path[0] == '\0' || options->rotate_bytes != 0))
    return EINVAL;
  if (options->path && options->path[0] == '\0') return EINVAL;

  struct xLogWriter_ *w = calloc(1, sizeof(*w));
  if (!w) return ENOMEM;
  xMutexInit(&w->mutex);
  xCondInit(&w->cond);
  w->max_records     = options->max_records;
  w->max_bytes       = options->max_bytes;
  w->reserve_records = options->reserve_records;
  w->reserve_bytes   = options->reserve_bytes;
  w->rotate_bytes    = options->rotate_bytes;
  w->rotate_files    = options->rotate_files;
  w->json_array      = options->json_array;
  w->use_stderr      = options->path == NULL;

  int open_error = 0;
  if (!w->use_stderr) {
    size_t path_len = strlen(options->path);
    if (path_len == SIZE_MAX) {
      open_error = ENAMETOOLONG;
      goto fail;
    }
    w->path = malloc(path_len + 1);
    if (!w->path) {
      open_error = ENOMEM;
      goto fail;
    }
    memcpy(w->path, options->path, path_len + 1);
    if (w->json_array) {
      w->fp = fopen(w->path, "wb+");
      if (!w->fp) {
        open_error = writer_errno();
        goto fail;
      }
      if (fputs("[]", w->fp) < 0 || fflush(w->fp) != 0 || fseek(w->fp, 1, SEEK_SET) != 0) {
        open_error = writer_errno();
        goto fail;
      }
      w->array_dirty = false;
      w->written     = 2;
    } else {
      w->fp = fopen(w->path, "ab");
      if (!w->fp) {
        open_error = writer_errno();
        goto fail;
      }
      if (fseek(w->fp, 0, SEEK_END) != 0) {
        open_error = writer_errno();
        goto fail;
      }
      long pos = ftell(w->fp);
      if (pos < 0) {
        open_error = writer_errno();
        goto fail;
      }
      w->written = (size_t)pos;
    }
  } else {
    w->fp = stderr;
  }

  int rc = xThreadCreate(&w->thread, writer_thread_main, w);
  if (rc != 0) {
    open_error = rc > 0 ? rc : (errno ? errno : EIO);
    goto fail;
  }
  *out = (xLogWriter)w;
  return 0;

fail:
  if (w->fp && w->fp != stderr) fclose(w->fp);
  free(w->path);
  xCondDestroy(&w->cond);
  xMutexDestroy(&w->mutex);
  free(w);
  return open_error != 0 ? open_error : EIO;
}

bool xLogWriterPush(xLogWriter writer, bool priority, size_t size_bytes, void *payload,
                    xLogEncodeFunc encode, xLogDropFunc drop) {
  if (!writer) {
    if (drop) drop(payload);
    return false;
  }
  struct xLogWriter_ *w    = (struct xLogWriter_ *)writer;
  struct WriterItem  *item = malloc(sizeof(*item));
  if (!item) {
    xMutexLock(&w->mutex);
    if (w->dropped != UINT64_MAX) w->dropped++;
    xMutexUnlock(&w->mutex);
    if (drop) drop(payload);
    return false;
  }
  item->next       = NULL;
  item->kind       = Writer_Data;
  item->size_bytes = size_bytes;
  item->payload    = payload;
  item->encode     = encode;
  item->drop       = drop;
  item->done       = NULL;
  item->context    = NULL;

  bool admitted = false;
  xMutexLock(&w->mutex);
  size_t record_ceiling = priority ? w->max_records : w->max_records - w->reserve_records;
  size_t byte_ceiling   = priority ? w->max_bytes : w->max_bytes - w->reserve_bytes;
  if (w->closed || w->pending_records >= record_ceiling || w->pending_bytes > byte_ceiling ||
      size_bytes > byte_ceiling - w->pending_bytes) {
    if (w->dropped != UINT64_MAX) w->dropped++;
  } else {
    if (!w->tail)
      w->head = item;
    else
      w->tail->next = item;
    w->tail = item;
    w->pending_records++;
    w->pending_bytes += size_bytes;
    if (w->accepted != UINT64_MAX) w->accepted++;
    admitted = true;
    xCondSignal(&w->cond);
  }
  xMutexUnlock(&w->mutex);

  if (!admitted) {
    free(item);
    if (drop) drop(payload);
  }
  return admitted;
}

static void writer_publish_control(xLogWriter writer, bool close, xLogFlushFunc done,
                                   void *context) {
  if (!writer) {
    if (done) done(context, EINVAL);
    return;
  }
  struct xLogWriter_ *w = (struct xLogWriter_ *)writer;

  struct WriterItem *item = malloc(sizeof(*item));
  if (!item) {
    int err = ENOMEM;
    xMutexLock(&w->mutex);
    if (w->thread_exited) err = writer_error_value(w);
    if (close) {
      w->closed = true;
      xCondBroadcast(&w->cond);
    }
    xMutexUnlock(&w->mutex);
    if (done) done(context, err);
    return;
  }
  item->next       = NULL;
  item->kind       = close ? Writer_Close : Writer_Flush;
  item->size_bytes = 0;
  item->payload    = NULL;
  item->encode     = NULL;
  item->drop       = NULL;
  item->done       = done;
  item->context    = context;

  int err = 0;
  xMutexLock(&w->mutex);
  if (w->thread_exited) {
    err = writer_error_value(w);
  } else {
    if (close) w->closed = true;
    if (!w->tail)
      w->head = item;
    else
      w->tail->next = item;
    w->tail = item;
    if (close)
      xCondBroadcast(&w->cond);
    else
      xCondSignal(&w->cond);
    item = NULL;
  }
  xMutexUnlock(&w->mutex);

  if (item) {
    free(item);
    if (done) done(context, err);
  }
}

void xLogWriterFlush(xLogWriter writer, xLogFlushFunc done, void *context) {
  writer_publish_control(writer, false, done, context);
}

void xLogWriterClose(xLogWriter writer, xLogFlushFunc done, void *context) {
  writer_publish_control(writer, true, done, context);
}

xLogWriterStats xLogWriterGetStats(xLogWriter writer) {
  xLogWriterStats stats;
  memset(&stats, 0, sizeof(stats));
  if (!writer) return stats;
  struct xLogWriter_ *w = (struct xLogWriter_ *)writer;
  xMutexLock(&w->mutex);
  stats.accepted        = w->accepted;
  stats.dropped         = w->dropped;
  stats.errors          = w->errors;
  stats.pending_records = w->pending_records;
  stats.pending_bytes   = w->pending_bytes;
  xMutexUnlock(&w->mutex);
  return stats;
}

void xLogWriterDestroy(xLogWriter writer) {
  if (!writer) return;
  struct xLogWriter_ *w           = (struct xLogWriter_ *)writer;
  bool                on_consumer = tl_writer == w;

  xMutexLock(&w->mutex);
  w->closed = true;
  if (on_consumer) w->self_destroy = true;
  if (!on_consumer) xCondBroadcast(&w->cond);
  xMutexUnlock(&w->mutex);
  if (on_consumer) return;

  xThreadJoin(w->thread);
  free(w->path);
  xCondDestroy(&w->cond);
  xMutexDestroy(&w->mutex);
  free(w);
}
