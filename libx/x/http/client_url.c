/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "client_url.h"

#include "client_pool.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <strings.h>
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <x/net/url.h>

static int safe_reference(const char *s) {
  for (; *s; s++) {
    if ((unsigned char)*s <= ' ' || *s == 127 || *s == '\\') return 0;
    if (*s == '%') {
      if (!isxdigit((unsigned char)s[1]) || !isxdigit((unsigned char)s[2])) return 0;
      s += 2;
    }
  }
  return 1;
}

/* RFC 3986 section 5.2.4 on an absolute path, preserving empty segments,
 * escaped dots and the query string. Output never overtakes input. */
static void remove_dots(char *path) {
  char *p = path, *out = path;
  while (*p == '/') {
    if (p[1] == '.') {
      int   parent = p[2] == '.';
      char *end    = p + 2 + parent;
      if (*end == '/' || *end == '?' || !*end) {
        if (parent) {
          while (out > path && out[-1] != '/')
            --out;
          if (out > path) --out;
        }
        p = end;
        if (*p != '/') *out++ = '/';
        continue;
      }
    }
    *out++ = *p++;
    while (*p && *p != '?' && *p != '/')
      *out++ = *p++;
  }
  if (out != p) memmove(out, p, strlen(p) + 1);
}

void xHttpUrlFree(xHttpUrl_ *url) {
  if (!url) return;
  free(url->host);
  memset(url, 0, sizeof(*url));
}

static int parse(xHttpUrl_ *out, const char *url, int normalize) {
  if (!out) return -1;
  memset(out, 0, sizeof(*out));
  xUrl raw;
  if (!url || !safe_reference(url) || xUrlParse(url, &raw) != xErrno_Ok) return -1;
  int      secure = raw.scheme_len == 5 && !strncasecmp(raw.scheme, "https", 5);
  uint16_t port   = xUrlPort(&raw);
  if (!secure && (raw.scheme_len != 4 || strncasecmp(raw.scheme, "http", 4))) goto fail;
  if (raw.userinfo || !port || (raw.port && !raw.port_len)) goto fail;

  int ipv6 = raw.host[-1] == '[';
  if (ipv6) {
    char suffix = raw.host[raw.host_len + 1];
    if (suffix && !strchr(":/?#", suffix)) goto fail;
  } else {
    for (size_t i = 0; i < raw.host_len; i++) {
      unsigned char c = raw.host[i];
      if (!isalnum(c) && !strchr("-._~!$&'()*+,;=%", c)) goto fail;
    }
  }

  size_t path_len       = raw.path_len ? raw.path_len : 1;
  size_t query_len      = raw.query ? raw.query_len + 1 : 0;
  size_t authority_size = raw.host_len + 9;
  size_t scheme_len     = secure ? 8 : 7;
  out->host = malloc(raw.host_len + 1 + 2 * authority_size + scheme_len + path_len + query_len);
  if (!out->host) goto fail;
  out->port   = port;
  out->secure = secure;
  for (size_t i = 0; i < raw.host_len; i++) {
    char c       = raw.host[i];
    out->host[i] = c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c;
  }
  out->host[raw.host_len] = 0;
  unsigned char addr[16];
  if (ipv6 && inet_pton(AF_INET6, out->host, addr) != 1) goto fail;
  out->authority = out->host + raw.host_len + 1;
  size_t n = (size_t)snprintf(out->authority, authority_size, ipv6 ? "[%s]" : "%s", out->host);
  if (port != (secure ? 443 : 80))
    snprintf(out->authority + n, authority_size - n, ":%u", (unsigned)port);

  out->effective = out->authority + authority_size;
  memcpy(out->effective, secure ? "https://" : "http://", scheme_len);
  size_t authority_len = strlen(out->authority);
  memcpy(out->effective + scheme_len, out->authority, authority_len);
  out->path = out->effective + scheme_len + authority_len;
  memcpy(out->path, raw.path_len ? raw.path : "/", path_len);
  if (query_len) memcpy(out->path + path_len, raw.query - 1, query_len);
  out->path[path_len + query_len] = 0;
  if (normalize) remove_dots(out->path);
  xUrlFree(&raw);
  return 0;
fail:
  xHttpUrlFree(out);
  xUrlFree(&raw);
  return -1;
}

int xHttpUrlParse(xHttpUrl_ *out, const char *url) {
  return parse(out, url, 1);
}

int xHttpUrlParseForward(xHttpUrl_ *out, const char *url) {
  return parse(out, url, 0);
}

int xHttpClientValidOrigin(const char *origin) {
  xHttpUrl_ parsed;
  if (!origin || strchr(origin, '#') || xHttpUrlParseForward(&parsed, origin)) return 0;
  int valid = !strcmp(parsed.path, "/");
  xHttpUrlFree(&parsed);
  return valid;
}

int xHttpUrlResolve(xHttpUrl_ *out, const xHttpUrl_ *base, const char *location, size_t len) {
  if (!location || !len || !base || !base->effective) return -1;
  /* An absolute URI inherits nothing. A network-path reference inherits
   * just the scheme, and a relative path inherits through the last slash. */
  size_t first = 0;
  while (first < len && !strchr("/:?#", location[first]))
    ++first;
  size_t keep = (size_t)(base->path - base->effective);
  if (first < len && location[first] == ':') {
    keep = 0;
  } else if (len >= 2 && location[0] == '/' && location[1] == '/') {
    keep = base->secure ? 6 : 5;
  } else if (location[0] == '#') {
    keep += strlen(base->path);
  } else if (location[0] != '/') {
    size_t path = strcspn(base->path, "?");
    if (location[0] != '?') {
      while (path && base->path[path - 1] != '/')
        --path;
    }
    keep += path;
  }

  char *url = malloc(keep + len + 1);
  if (!url) return -1;
  memcpy(url, base->effective, keep);
  memcpy(url + keep, location, len);
  url[keep + len] = 0;
  int rc          = xHttpUrlParse(out, url);
  free(url);
  return rc;
}
