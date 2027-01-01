/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "bencode_private.h"

#include <stdlib.h>
#include <string.h>

#define BT_MAX_DEPTH 64

typedef struct {
  BtDoc         *doc;
  const uint8_t *data;
  size_t         len;
  size_t         pos;
  size_t         capacity;
  size_t         max_nodes;
  size_t         depth;
} BtDecode;

static xErrno btNodePush(BtDecode *d, const BtNode *node) {
  if (d->doc->count >= d->max_nodes) return xErrno_InvalidArg;
  if (d->doc->count == d->capacity) {
    size_t capacity = d->capacity ? d->capacity * 2 : 32;
    if (capacity <= d->capacity || capacity > d->max_nodes) capacity = d->max_nodes;
    if (capacity <= d->doc->count || capacity > SIZE_MAX / sizeof(BtNode)) return xErrno_InvalidArg;
    BtNode *nodes = realloc(d->doc->root, capacity * sizeof(*nodes));
    if (!nodes) return xErrno_NoMemory;
    d->doc->root = nodes;
    d->capacity  = capacity;
  }
  d->doc->root[d->doc->count++] = *node;
  return xErrno_Ok;
}

/* Parse and validate a string length prefix. Leading zeroes, signs, and
 * non-digits fail; overflow and payloads past the input fail without
 * allocating from the declared length. */
static int btLength(BtDecode *d, size_t *out) {
  if (d->pos >= d->len) return 0;
  if (d->data[d->pos] == '0') {
    ++d->pos;
  } else if (d->data[d->pos] >= '1' && d->data[d->pos] <= '9') {
    size_t value = 0;
    while (d->pos < d->len && d->data[d->pos] >= '0' && d->data[d->pos] <= '9') {
      unsigned digit = d->data[d->pos] - '0';
      if (value > (SIZE_MAX - digit) / 10) return 0;
      value = value * 10 + digit;
      ++d->pos;
    }
    if (d->pos >= d->len || d->data[d->pos] != ':') return 0;
    if (value > d->len - d->pos - 1) return 0;
    *out = value;
    ++d->pos;
    return 1;
  } else {
    return 0;
  }
  if (d->pos >= d->len || d->data[d->pos] != ':') return 0;
  *out = 0;
  ++d->pos;
  return 1;
}

/* Parse i<decimal>e within int64 range; reject negative zero and leading 0. */
static int btIntegerValue(BtDecode *d, int64_t *out) {
  size_t at = d->pos;
  if (at >= d->len || d->data[at] != 'i') return 0;
  ++at;
  int negative = 0;
  if (at < d->len && d->data[at] == '-') {
    negative = 1;
    ++at;
  }
  if (at >= d->len || d->data[at] < '0' || d->data[at] > '9') return 0;
  uint64_t limit = negative ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
  uint64_t value = 0;
  if (d->data[at] == '0') {
    ++at;
  } else {
    while (at < d->len && d->data[at] >= '0' && d->data[at] <= '9') {
      unsigned digit = d->data[at] - '0';
      if (value > (limit - digit) / 10) return 0;
      value = value * 10 + digit;
      ++at;
    }
  }
  if (at >= d->len || d->data[at] != 'e') return 0;
  if (negative && value == 0) return 0;
  *out =
    negative ? (value == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)value) : (int64_t)value;
  d->pos = at + 1;
  return 1;
}

static int btSpanOrder(BtSpan a, BtSpan b) {
  size_t n     = a.len < b.len ? a.len : b.len;
  int    order = n ? memcmp(a.data, b.data, n) : 0;
  if (order) return order;
  return a.len < b.len ? -1 : a.len > b.len ? 1 : 0;
}

static xErrno btParseValue(BtDecode *d, int strict);

static xErrno btParseString(BtDecode *d, BtSpan *out) {
  size_t start  = d->pos;
  size_t length = 0;
  if (!btLength(d, &length)) return xErrno_InvalidArg;
  BtSpan value = {d->data + d->pos, length};
  d->pos += length;
  BtNode node = {.kind = BT_STR, .raw = {d->data + start, d->pos - start}, .str = value, .skip = 1};
  xErrno err  = btNodePush(d, &node);
  if (!err && out) *out = value;
  return err;
}

static xErrno btParseContainer(BtDecode *d, BtKind kind, int strict) {
  if (d->depth >= BT_MAX_DEPTH) return xErrno_InvalidArg;
  size_t start = d->pos;
  size_t root  = d->doc->count;
  ++d->pos;
  BtNode node = {.kind = kind, .raw = {d->data + start, 0}};
  xErrno err  = btNodePush(d, &node);
  if (err) return err;
  ++d->depth;
  size_t count         = 0;
  int    have_previous = 0;
  BtSpan previous      = {NULL, 0};
  for (;;) {
    if (d->pos >= d->len) return xErrno_InvalidArg;
    if (d->data[d->pos] == 'e') {
      ++d->pos;
      break;
    }
    if (kind == BT_DICT) {
      if (d->data[d->pos] < '0' || d->data[d->pos] > '9') return xErrno_InvalidArg;
      BtSpan key = {NULL, 0};
      err        = btParseString(d, &key);
      if (err) return err;
      if (strict && have_previous && btSpanOrder(previous, key) >= 0) return xErrno_InvalidArg;
      previous      = key;
      have_previous = 1;
      if (d->pos >= d->len || d->data[d->pos] == 'e') return xErrno_InvalidArg;
    }
    err = btParseValue(d, strict);
    if (err) return err;
    ++count;
  }
  --d->depth;
  BtNode *stored = &d->doc->root[root];
  stored->raw    = (BtSpan){d->data + start, d->pos - start};
  stored->count  = count;
  stored->skip   = d->doc->count - root;
  return xErrno_Ok;
}

static xErrno btParseValue(BtDecode *d, int strict) {
  if (d->pos >= d->len) return xErrno_InvalidArg;
  uint8_t first = d->data[d->pos];
  if (first == 'i') {
    size_t start = d->pos;
    BtNode node  = {.kind = BT_INT, .skip = 1};
    if (!btIntegerValue(d, &node.integer)) return xErrno_InvalidArg;
    node.raw = (BtSpan){d->data + start, d->pos - start};
    return btNodePush(d, &node);
  }
  if (first >= '0' && first <= '9') return btParseString(d, NULL);
  if (first == 'l') return btParseContainer(d, BT_LIST, strict);
  if (first == 'd') return btParseContainer(d, BT_DICT, strict);
  return xErrno_InvalidArg;
}

xErrno btDecode(BtSpan input, size_t max_nodes, int strict, BtDoc *out) {
  if (!out) return xErrno_InvalidArg;
  *out = (BtDoc){0};
  if ((!input.data && input.len) || !input.len || !max_nodes) return xErrno_InvalidArg;
  BtDecode d   = {.doc = out, .data = input.data, .len = input.len, .max_nodes = max_nodes};
  xErrno   err = btParseValue(&d, strict);
  if (err) btDocFree(out);
  return err;
}

void btDocFree(BtDoc *doc) {
  if (!doc) return;
  free(doc->root);
  *doc = (BtDoc){0};
}

const BtNode *btNext(const BtNode *node) {
  return node ? node + node->skip : NULL;
}

int btEqual(BtSpan value, const char *literal) {
  if (!literal) return 0;
  size_t len = strlen(literal);
  return value.len == len && (!len || (value.data && memcmp(value.data, literal, len) == 0));
}

const BtNode *btGet(const BtNode *dict, const char *key) {
  if (!dict || dict->kind != BT_DICT || !key) return NULL;
  size_t        len  = strlen(key);
  const BtNode *node = dict + 1;
  for (size_t i = 0; i < dict->count; ++i) {
    const BtNode *value = node + 1;
    if (node->kind == BT_STR && node->str.len == len &&
        (!len || (node->str.data && memcmp(node->str.data, key, len) == 0)))
      return value;
    node = btNext(value);
  }
  return NULL;
}

static void btWrite(BtWriter *w, const void *data, size_t len) {
  if (!w || w->error) return;
  if (!w->data) {
    if (len) w->error = xErrno_InvalidArg;
    return;
  }
  if (w->len > w->cap || len > w->cap - w->len) {
    w->error = xErrno_Busy;
    return;
  }
  if (len) memcpy(w->data + w->len, data, len);
  w->len += len;
}

void btPut(BtWriter *w, const void *data, size_t len) {
  if (!w || w->error) return;
  if (!data && len) {
    w->error = xErrno_InvalidArg;
    return;
  }
  btWrite(w, data, len);
}

void btText(BtWriter *w, const char *text) {
  if (!w || w->error) return;
  if (!text) {
    w->error = xErrno_InvalidArg;
    return;
  }
  btWrite(w, text, strlen(text));
}

static size_t btDecimal(uint8_t *out, uint64_t value) {
  uint8_t digits[20];
  size_t  count = 0;
  do {
    digits[count++] = (uint8_t)('0' + value % 10);
    value /= 10;
  } while (value);
  for (size_t i = 0; i < count; ++i)
    out[i] = digits[count - 1 - i];
  return count;
}

void btString(BtWriter *w, BtSpan value) {
  if (!w || w->error) return;
  if (!w->data) {
    w->error = xErrno_InvalidArg;
    return;
  }
  if (!value.data && value.len) {
    w->error = xErrno_InvalidArg;
    return;
  }
  uint8_t prefix[24];
  size_t  prefix_len   = btDecimal(prefix, value.len);
  prefix[prefix_len++] = ':';
  if (w->len > w->cap || prefix_len > w->cap - w->len || value.len > w->cap - w->len - prefix_len) {
    w->error = xErrno_Busy;
    return;
  }
  memcpy(w->data + w->len, prefix, prefix_len);
  w->len += prefix_len;
  btPut(w, value.data, value.len);
}

void btInteger(BtWriter *w, int64_t value) {
  if (!w || w->error) return;
  uint8_t text[24];
  size_t  len = 0;
  text[len++] = 'i';
  uint64_t magnitude;
  if (value < 0) {
    text[len++] = '-';
    magnitude   = (uint64_t)(-(value + 1)) + 1u;
  } else {
    magnitude = (uint64_t)value;
  }
  len += btDecimal(text + len, magnitude);
  text[len++] = 'e';
  btWrite(w, text, len);
}
