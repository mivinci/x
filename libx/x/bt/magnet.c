/*
 * Copyright 2027 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * magnet.c - Pure in-memory magnet URI decomposition
 */

#include "magnet_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/error.h>
#include <x/base/hex.h>

#define BT_MAGNET_MAX_URI 65536u

static int btMagnetBase32Val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= '2' && c <= '7') return c - '2' + 26;
  return -1;
}

static void btMagnetWipe(void *ptr, size_t len) {
  volatile uint8_t *p = (volatile uint8_t *)ptr;
  while (len--)
    *p++ = 0;
}

static int btMagnetSchemeOk(const char *uri) {
  static const char kScheme[] = "magnet";
  for (size_t i = 0; i < 6; ++i) {
    char c = uri[i];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (c != kScheme[i]) return 0;
  }
  return uri[6] == ':' && uri[7] == '?';
}

// Split on raw delimiters first. Percent-decoding in place cannot grow the
// string or turn an escaped ampersand into a second query parameter.
static bool decode(char *text) {
  char *out = text;
  while (*text) {
    if (*text != '%') {
      *out++ = *text++;
      continue;
    }
    uint8_t byte;
    size_t  n = 1;
    if (!text[1] || !text[2] || xHexDecode(text + 1, 2, &byte, &n) || !byte) return false;
    *out++ = (char)byte;
    text += 3;
  }
  *out = 0;
  return true;
}

/* RFC 4648 Base32 without padding, 32 characters -> 20 bytes. */
static int btMagnetBase32Decode(const char *src, size_t len, uint8_t *dst) {
  if (len != 32) return -1;
  uint32_t acc  = 0;
  int      bits = 0;
  size_t   out  = 0;
  for (size_t i = 0; i < len; ++i) {
    int v = btMagnetBase32Val(src[i]);
    if (v < 0) return -1;
    acc = (acc << 5) | (uint32_t)v;
    bits += 5;
    if (bits >= 8) {
      bits -= 8;
      dst[out++] = (uint8_t)(acc >> bits);
      acc &= (1u << bits) - 1u;
    }
  }
  return bits == 0 && out == 20 ? 0 : -1;
}

static bool identity(BtMagnet *magnet, const char *value) {
  bool v1 = !strncmp(value, "urn:btih:", 9);
  if (!v1 && strncmp(value, "urn:btmh:", 9)) return true;
  value += 9;
  if (!v1) {
    // SHA-256 multihash, followed by its full 32-byte digest.
    if (strncmp(value, "1220", 4)) return false;
    value += 4;
  }
  size_t  len = strlen(value);
  uint8_t digest[32];
  size_t  size = v1 ? 20 : 32;
  if (v1 && len == 32) {
    if (btMagnetBase32Decode(value, len, digest)) return false;
  } else if (len != 2 * size || xHexDecode(value, len, digest, &size)) {
    return false;
  }
  int     *seen   = v1 ? &magnet->has_v1 : &magnet->has_v2;
  uint8_t *stored = v1 ? magnet->v1 : magnet->v2;
  if (*seen) return !memcmp(stored, digest, size);
  *seen = 1;
  memcpy(stored, digest, size);
  return true;
}

static bool parameter(BtMagnet *magnet, char *key) {
  char *value = strchr(key, '=');
  if (!value) return decode(key);
  *value++ = 0;
  if (!decode(key) || !decode(value)) return false;
  if (!strcmp(key, "xt")) return identity(magnet, value);
  if (!strcmp(key, "dn") && !magnet->display_name) {
    magnet->display_name = value;
  } else if (!strcmp(key, "tr")) {
    if (magnet->tracker_count == BT_MAGNET_MAX_ITEMS) return false;
    magnet->trackers[magnet->tracker_count++] = value;
  } else if (!strcmp(key, "x.pe")) {
    if (magnet->peer_count == BT_MAGNET_MAX_ITEMS) return false;
    magnet->peers[magnet->peer_count++] = value;
  }
  return true;
}

xErrno btMagnetParse(const char *uri, size_t len, BtMagnet *out) {
  if (!out) return xErrno_InvalidArg;
  *out = (BtMagnet){0};
  if (!uri || len < 8 || len > BT_MAGNET_MAX_URI || !btMagnetSchemeOk(uri) || memchr(uri, 0, len))
    return xErrno_InvalidArg;

  size_t size  = len - 8;
  char  *query = malloc(size + 1);
  if (!query) return xErrno_NoMemory;
  memcpy(query, uri + 8, size);
  query[size]       = 0;
  out->storage      = query;
  out->storage_size = size + 1;
  while (query) {
    char *next = strchr(query, '&');
    if (next) *next++ = 0;
    if (!parameter(out, query)) {
      btMagnetFree(out);
      return xErrno_InvalidArg;
    }
    query = next;
  }
  if (!out->has_v1 && !out->has_v2) {
    btMagnetFree(out);
    return xErrno_InvalidArg;
  }
  if (!out->display_name && !out->tracker_count && !out->peer_count) {
    free(out->storage);
    out->storage      = NULL;
    out->storage_size = 0;
  }
  return xErrno_Ok;
}

void btMagnetFree(BtMagnet *magnet) {
  if (!magnet) return;
  btMagnetWipe(magnet->storage, magnet->storage_size);
  free(magnet->storage);
  btMagnetWipe(magnet, sizeof(*magnet));
}
