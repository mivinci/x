/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XHTTP_FIELD_H
#define XHTTP_FIELD_H

#include <stddef.h>
#include <string.h>

/* Check the separate name and value before serializing a header line.
 * The parsers also use these checks with non-NUL-terminated slices. */
static inline int xHttpValidFieldName(const char *s, size_t len) {
  if (!len) return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char ch = s[i];
    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) continue;
    if (!ch || !strchr("!#$%&'*+-.^_`|~", ch)) return 0;
  }
  return 1;
}

static inline int xHttpValidFieldValue(const char *s, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = s[i];
    if ((c < 32 && c != '\t') || c == 127) return 0;
  }
  return 1;
}

#endif /* XHTTP_FIELD_H */
