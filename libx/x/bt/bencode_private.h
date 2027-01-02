/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XBT_BENCODE_PRIVATE_H
#define XBT_BENCODE_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include <x/base/base.h>
#include <x/base/error.h>

typedef struct {
  const uint8_t *data;
  size_t         len;
} BtSpan;

typedef enum {
  BT_INT,
  BT_STR,
  BT_LIST,
  BT_DICT,
} BtKind;

/* Nodes form a flat pre-order array borrowed from the decode input. skip is
 * the subtree size including the node itself; children start at node + 1 and
 * dictionary entries alternate key and value. */
typedef struct BtNode {
  BtKind  kind;
  BtSpan  raw;
  BtSpan  str;
  int64_t integer;
  size_t  count;
  size_t  skip;
} BtNode;

typedef struct {
  BtNode *root;
  size_t  count;
} BtDoc;

/* Decode one value. raw.len may be shorter than input.len when trailing bytes
 * follow the value. Failure clears out. strict requires dictionary keys to be
 * strictly increasing by raw bytes; zero accepts unordered keys. */
XCAPI_LOCAL(xErrno) btDecode(BtSpan input, size_t max_nodes, int strict, BtDoc *out);
XCAPI_LOCAL(void) btDocFree(BtDoc *doc);
XCAPI_LOCAL(const BtNode *) btGet(const BtNode *dict, const char *key);
XCAPI_LOCAL(const BtNode *) btNext(const BtNode *node);
XCAPI_LOCAL(int) btEqual(BtSpan value, const char *literal);

/* Fixed-capacity, sticky-error writer. Capacity failure sets xErrno_Busy. */
typedef struct {
  uint8_t *data;
  size_t   len;
  size_t   cap;
  xErrno   error;
} BtWriter;

XCAPI_LOCAL(void) btPut(BtWriter *w, const void *data, size_t len);
XCAPI_LOCAL(void) btText(BtWriter *w, const char *text);
XCAPI_LOCAL(void) btString(BtWriter *w, BtSpan value);
XCAPI_LOCAL(void) btInteger(BtWriter *w, int64_t value);

#endif // XBT_BENCODE_PRIVATE_H
