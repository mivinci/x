/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "process.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <wchar.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "process_private.h"

static int same_name(const xProcessChar *a, const xProcessChar *b, size_t len) {
#ifdef _WIN32
  // Windows environment names are case-insensitive regardless of CRT locale.
  const wchar_t *end = wcschr(a, L'=');
  if (!end || (size_t)(end - a) + 1 != len || len > INT_MAX) return 0;
  return CompareStringOrdinal(a, (int)len, b, (int)len, TRUE) == CSTR_EQUAL;
#else
  return strncmp(a, b, len) == 0;
#endif
}

int xProcessEnvironment(const xProcessConf *conf, const xProcessChar *const *inherited,
                        const xProcessChar ***out) {
  size_t count = 0;
  if (conf->extend_env && inherited)
    while (inherited[count])
      ++count;
  size_t extra = 0;
  while (conf->env[extra])
    ++extra;
  const xProcessChar **entries = calloc(count + extra + 1, sizeof(*entries));
  if (!entries) return ENOMEM;
  if (count) memcpy(entries, inherited, count * sizeof(*entries));

  for (size_t i = 0; i < extra; ++i) {
    const xProcessChar *entry = conf->env[i];
    size_t              len   = 0;
    while (entry[len] && entry[len] != '=')
      ++len;
    if (!len || !entry[len]) {
      free(entries);
      return EINVAL;
    }
    // Compare through '=' so a prefix never shadows a longer name.
    size_t j = 0;
    while (j < count && !same_name(entries[j], entry, len + 1))
      ++j;
    entries[j] = entry;
    if (j == count) ++count;
  }
  *out = entries;
  return 0;
}
