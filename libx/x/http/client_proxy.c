/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client_proxy.c - Outbound HTTP and SOCKS5 proxies
 */

#include "client_proxy.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <strings.h>
#endif
#include <errno.h>
#include <llhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <x/base/base64.h>
#include <x/base/hex.h>
#include <x/net/url.h>

/* Hostnames and SOCKS5 domain lengths fit in one octet. */
typedef struct {
  char    name[256];
  uint8_t addr[16];
  size_t  addr_len;
} ProxyHost;

static int parse_host(ProxyHost *host, const char *name) {
  size_t len       = strlen(name);
  int    bracketed = name[0] == '[';
  if (bracketed) {
    if (len < 3 || name[len - 1] != ']') return -1;
    name++;
    len -= 2;
  }
  if (!len || len >= sizeof(host->name)) return -1;
  memcpy(host->name, name, len);
  host->name[len] = '\0';

  if (inet_pton(AF_INET6, host->name, host->addr) == 1) {
    host->addr_len = 16;
    return 0;
  }
  if (bracketed) return -1;
  if (inet_pton(AF_INET, host->name, host->addr) == 1) {
    host->addr_len = 4;
    return 0;
  }

  /* This name may also be written verbatim into the CONNECT authority. */
  host->addr_len = 0;
  for (size_t i = 0; i < len; i++) {
    char c = name[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_')
      continue;
    if (c != '.' || !i || name[i - 1] == '.') return -1;
  }
  return 0;
}

/* Keep bare IPv6 literals intact. A port on IPv6 requires brackets. */
static int split_port(char *name, uint16_t *port) {
  char *start = name;
  if (*name == '[') {
    start = strchr(name, ']');
    if (!start) return -1;
  }
  char *colon = strchr(start, ':');
  if (!colon || strchr(colon + 1, ':')) return 0;

  *colon   = '\0';
  xUrl url = {.port = colon + 1, .port_len = strlen(colon + 1)};
  *port    = xUrlPort(&url);
  return *port ? 0 : -1;
}

static int match_network(const ProxyHost *host, const ProxyHost *network, const char *prefix) {
  if (!host->addr_len || host->addr_len != network->addr_len) return 0;
  unsigned bits = (unsigned)host->addr_len * 8;
  if (prefix) {
    if (!*prefix) return 0;
    bits = 0;
    for (; *prefix; prefix++) {
      if (*prefix < '0' || *prefix > '9') return 0;
      bits = bits * 10 + (unsigned)(*prefix - '0');
      if (bits > host->addr_len * 8) return 0;
    }
  }
  size_t bytes = bits / 8;
  if (memcmp(host->addr, network->addr, bytes)) return 0;
  unsigned rest = bits % 8;
  return !rest || ((host->addr[bytes] ^ network->addr[bytes]) >> (8 - rest)) == 0;
}

static int match_rule(const ProxyHost *host, uint16_t port, char *rule) {
  uint16_t rule_port = port;
  if (split_port(rule, &rule_port) || rule_port != port) return 0;
  if (!strcmp(rule, "*")) return 1;

  char *prefix = strchr(rule, '/');
  if (prefix) *prefix++ = '\0';
  if (*rule == '.') rule++;
  ProxyHost pattern;
  if (parse_host(&pattern, rule)) return 0;
  if (prefix || host->addr_len || pattern.addr_len) return match_network(host, &pattern, prefix);

  size_t len    = strlen(host->name);
  size_t suffix = strlen(rule);
  if (host->name[len - 1] == '.') len--;
  if (rule[suffix - 1] == '.') suffix--;
  return len >= suffix && (len == suffix || host->name[len - suffix - 1] == '.') &&
         !strncasecmp(host->name + len - suffix, rule, suffix);
}

static int bypass_proxy(const char *list, const ProxyHost *host, uint16_t port) {
  while (list && *list) {
    list += strspn(list, ", \t\r\n");
    size_t      len   = strcspn(list, ",");
    const char *entry = list;
    list += len;
    while (len && strchr(" \t\r\n", entry[len - 1]))
      len--;

    char rule[sizeof(host->name) + 12]; /* brackets, CIDR and port */
    if (!len || len >= sizeof(rule)) continue;
    memcpy(rule, entry, len);
    rule[len] = '\0';
    if (match_rule(host, port, rule)) return 1;
  }
  return 0;
}

static const char *env_option(const char *lower, const char *upper) {
  const char *value = getenv(lower);
  if ((!value || !*value) && upper) value = getenv(upper);
  return value && *value ? value : NULL;
}

/* Authentication data is sensitive even after Base64 encoding. */
static void free_secret(void *data, size_t len) {
  volatile uint8_t *p = data;
  for (size_t i = 0; i < len; i++)
    p[i] = 0;
  free(data);
}

void xHttpProxyFree(xHttpProxy_ *proxy) {
  if (!proxy) return;
  free(proxy->host);
  if (proxy->authorization) free_secret(proxy->authorization, strlen(proxy->authorization));
  free_secret(proxy->socks_auth, proxy->socks_auth_len);
  memset(proxy, 0, sizeof(*proxy));
}

/* Decode user and password independently so an escaped colon stays data. */
static int decode_part(const char *src, size_t len, uint8_t *dst, size_t *written) {
  size_t n = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t c = (uint8_t)src[i];
    if (c == '%') {
      size_t one = 1;
      if (len - i < 3 || xHexDecode(src + i + 1, 2, &c, &one)) return -1;
      i += 2;
    } else if (c == ' ') {
      return -1;
    }
    if (c < 0x20 || c == 0x7f) return -1;
    dst[n++] = c;
  }
  *written = n;
  return 0;
}

static int parse_credentials(xHttpProxy_ *proxy, const char *src, size_t len) {
  const char *colon      = memchr(src, ':', len);
  size_t      user_len   = colon ? (size_t)(colon - src) : len;
  size_t      pass_start = user_len + (colon != NULL);

  /* Allow space for RFC 1929 framing and for Base64 expansion below. */
  if (len > SIZE_MAX / 2 - 16) return -1;
  uint8_t *buf = malloc(len + 3);
  if (!buf) return -1;
  uint8_t *user = buf + (proxy->socks5 ? 2 : 0);
  size_t   ulen, plen;
  if (decode_part(src, user_len, user, &ulen) ||
      decode_part(src + pass_start, len - pass_start, user + ulen + 1, &plen))
    goto fail;

  if (proxy->socks5) {
    if (!ulen || !plen || ulen > 255 || plen > 255) goto fail;
    buf[0]                = 1;
    buf[1]                = (uint8_t)ulen;
    user[ulen]            = (uint8_t)plen;
    proxy->socks_auth     = buf;
    proxy->socks_auth_len = 3 + ulen + plen;
    return 0;
  }

  if (memchr(user, ':', ulen)) goto fail;
  user[ulen]   = ':';
  size_t size  = XBASE64_ENCODE_MAXLEN(ulen + 1 + plen);
  char  *value = malloc(6 + size);
  if (!value) goto fail;
  memcpy(value, "Basic ", 6);
  if (xBase64Encode(buf, ulen + 1 + plen, value + 6, &size)) {
    free_secret(value, 6 + size);
    goto fail;
  }
  proxy->authorization = value;
  free_secret(buf, len + 3);
  return 0;

fail:
  free_secret(buf, len + 3);
  return -1;
}

static int parse_proxy_url(xHttpProxy_ *out, const char *url, int secure) {
  const char *scheme_end = strstr(url, "://");
  if (scheme_end) {
    size_t len = (size_t)(scheme_end - url);
    if (len == 6 && !strncasecmp(url, "socks5", len)) {
      out->socks5    = 1;
      out->local_dns = 1;
    } else if (len == 7 && !strncasecmp(url, "socks5h", len)) {
      out->socks5 = 1;
    } else if (len != 4 || strncasecmp(url, "http", len)) {
      return -1;
    }
    url = scheme_end + 3;
  } else if (url[0] == '/' && url[1] == '/') {
    url += 2;
  }
  out->forward = !out->socks5 && !secure;
  out->port    = 1080; /* Default proxy port for the existing client API. */

  /* Split userinfo before making a writable copy of the endpoint. */
  size_t len = strcspn(url, "/?#");
  if (url[len] && strcmp(url + len, "/")) return -1;
  const char *at       = memchr(url, '@', len);
  const char *endpoint = at ? at + 1 : url;
  len -= (size_t)(endpoint - url);
  ProxyHost host;
  char      authority[sizeof(host.name) + 8];
  if (!len || len >= sizeof(authority) || memchr(endpoint, '@', len)) return -1;
  memcpy(authority, endpoint, len);
  authority[len] = '\0';

  if (split_port(authority, &out->port) || parse_host(&host, authority)) return -1;
  out->host = strdup(host.name);
  if (!out->host) return -1;
  return at ? parse_credentials(out, url, (size_t)(at - url)) : 0;
}

int xHttpProxyParse(xHttpProxy_ *out, const char *proxy, const char *no_proxy, const char *host,
                    uint16_t port, int secure) {
  if (!out) return -1;
  memset(out, 0, sizeof(*out));
  if (!host || !*host || !port) return -1;
  if (!proxy) {
    /* HTTP_PROXY can originate from an incoming Proxy header in a CGI environment. */
    proxy = secure ? env_option("https_proxy", "HTTPS_PROXY") : env_option("http_proxy", NULL);
    if (!proxy) proxy = env_option("all_proxy", "ALL_PROXY");
  }
  if (!proxy || !*proxy) return 0;
  if (!no_proxy) no_proxy = env_option("no_proxy", "NO_PROXY");
  ProxyHost origin;
  if (parse_host(&origin, host)) return -1;
  if (bypass_proxy(no_proxy, &origin, port)) return 0;

  if (parse_proxy_url(out, proxy, secure)) {
    xHttpProxyFree(out);
    return -1;
  }
  return 0;
}

enum {
  CONNECT_STATUS_LEN   = sizeof("HTTP/1.1 200") - 1,
  CONNECT_HEADER_LIMIT = 32768
};

/* Each stage sends its pending bytes once, then waits for one reply. */
enum TunnelStage {
  HTTP_CONNECT_REPLY,
  SOCKS_METHOD,
  SOCKS_AUTH,
  SOCKS_REPLY,
  SOCKS_NAME_LENGTH,
  SOCKS_BOUND_ADDRESS,
  TUNNEL_DONE,
  TUNNEL_FAILED
};

struct xHttpTunnel_ {
  enum TunnelStage stage;
  const uint8_t   *pending;
  size_t           remaining;
  uint8_t         *secret; /* CONNECT request or RFC 1929 credentials */
  size_t           secret_len;
  uint8_t          reply[255 + 2];
  size_t           received;
  size_t           needed;

  llhttp_t parser;
  size_t   header_bytes;
  uint8_t  request[4 + 1 + 255 + 2]; /* SOCKS5 CONNECT */
  size_t   request_len;
};

static void clear_secret(xHttpTunnel_ *t) {
  t->pending   = NULL;
  t->remaining = 0;
  free_secret(t->secret, t->secret_len);
  t->secret     = NULL;
  t->secret_len = 0;
}

void xHttpTunnelDestroy(xHttpTunnel_ *t) {
  if (!t) return;
  clear_secret(t);
  free(t);
}

static void exchange(xHttpTunnel_ *t, enum TunnelStage stage, const uint8_t *data, size_t len,
                     size_t reply_len) {
  t->stage     = stage;
  t->pending   = data;
  t->remaining = len;
  t->needed    = reply_len;
  t->received  = 0;
}

static int connect_headers_complete(llhttp_t *parser) {
  (void)parser;
  return HPE_PAUSED;
}

static int start_http(xHttpTunnel_ *t, const xHttpProxy_ *proxy, const ProxyHost *host,
                      uint16_t port) {
  static const llhttp_settings_t settings = {.on_headers_complete = connect_headers_complete};
  char                           authority[sizeof(host->name) + 8];
  snprintf(authority, sizeof(authority), host->addr_len == 16 ? "[%s]:%u" : "%s:%u", host->name,
           (unsigned)port);

  const char *auth   = proxy->authorization;
  const char *format = "CONNECT %s HTTP/1.1\r\nHost: %s%s%s\r\n\r\n";
  const char *field  = auth ? "\r\nProxy-Authorization: " : "";
  size_t size = strlen(format) + 2 * strlen(authority) + strlen(field) + (auth ? strlen(auth) : 0);
  t->secret   = malloc(size);
  if (!t->secret) return -1;
  t->secret_len = size;
  int len =
    snprintf((char *)t->secret, size, format, authority, authority, field, auth ? auth : "");
  if (len < 0 || (size_t)len >= size) return -1;

  llhttp_init(&t->parser, HTTP_RESPONSE, &settings);
  exchange(t, HTTP_CONNECT_REPLY, t->secret, (size_t)len, CONNECT_STATUS_LEN);
  return 0;
}

static int start_socks(xHttpTunnel_ *t, const xHttpProxy_ *proxy, const ProxyHost *host,
                       uint16_t port) {
  static const uint8_t plain[]     = {5, 1, 0};
  static const uint8_t with_auth[] = {5, 2, 0, 2};

  uint8_t *p = t->request;
  *p++       = 5;
  *p++       = 1; /* CONNECT */
  *p++       = 0;
  if (host->addr_len) {
    *p++ = host->addr_len == 4 ? 1 : 4;
    memcpy(p, host->addr, host->addr_len);
    p += host->addr_len;
  } else {
    if (proxy->local_dns) return -1;
    size_t len = strlen(host->name);
    *p++       = 3;
    *p++       = (uint8_t)len;
    memcpy(p, host->name, len);
    p += len;
  }
  *p++           = (uint8_t)(port >> 8);
  *p++           = (uint8_t)port;
  t->request_len = (size_t)(p - t->request);

  if (proxy->socks_auth) {
    t->secret = malloc(proxy->socks_auth_len);
    if (!t->secret) return -1;
    t->secret_len = proxy->socks_auth_len;
    memcpy(t->secret, proxy->socks_auth, t->secret_len);
    exchange(t, SOCKS_METHOD, with_auth, sizeof(with_auth), 2);
  } else {
    exchange(t, SOCKS_METHOD, plain, sizeof(plain), 2);
  }
  return 0;
}

xHttpTunnel_ *xHttpTunnelCreate(const xHttpProxy_ *proxy, const char *host, uint16_t port) {
  if (!proxy || !proxy->host || proxy->forward || !host || !port) return NULL;
  ProxyHost target;
  if (parse_host(&target, host)) return NULL;

  xHttpTunnel_ *t = calloc(1, sizeof(*t));
  if (!t) return NULL;
  int rc =
    proxy->socks5 ? start_socks(t, proxy, &target, port) : start_http(t, proxy, &target, port);
  if (rc) {
    xHttpTunnelDestroy(t);
    return NULL;
  }
  return t;
}

/* After the fixed status prefix, read one byte at a time. The next byte after
 * the blank line may already belong to the origin. */
static int http_reply(xHttpTunnel_ *t) {
  /* llhttp also accepts RTSP responses. */
  if (t->needed == CONNECT_STATUS_LEN && memcmp(t->reply, "HTTP/1.", 7)) return -1;
  t->header_bytes += t->needed;
  llhttp_errno_t rc = llhttp_execute(&t->parser, (const char *)t->reply, t->needed);
  t->received       = 0;
  t->needed         = 1;
  if (rc == HPE_OK) return 0;
  if (rc != HPE_PAUSED || t->parser.http_major != 1 || t->parser.http_minor > 1) return -1;

  int status = t->parser.status_code;
  if (status >= 200 && status < 300) {
    t->stage = TUNNEL_DONE;
    return 0;
  }
  if (status < 100 || status >= 200 || status == 101) return -1;
  llhttp_reset(&t->parser);
  t->needed = CONNECT_STATUS_LEN;
  return 0;
}

static int socks_reply(xHttpTunnel_ *t) {
  const uint8_t *r = t->reply;
  switch (t->stage) {
  case SOCKS_METHOD:
    if (r[0] != 5) return -1;
    if (r[1] == 2 && t->secret) {
      exchange(t, SOCKS_AUTH, t->secret, t->secret_len, 2);
      return 0;
    }
    if (r[1] != 0) return -1;
    clear_secret(t);
    break;
  case SOCKS_AUTH:
    if (r[0] != 1 || r[1] != 0) return -1;
    break;
  case SOCKS_REPLY:
    if (r[0] != 5 || r[1] != 0 || r[2] != 0) return -1;
    if (r[3] == 3) {
      exchange(t, SOCKS_NAME_LENGTH, NULL, 0, 1);
    } else if (r[3] == 1 || r[3] == 4) {
      exchange(t, SOCKS_BOUND_ADDRESS, NULL, 0, r[3] == 1 ? 6 : 18);
    } else {
      return -1;
    }
    return 0;
  case SOCKS_NAME_LENGTH:
    if (!r[0]) return -1;
    exchange(t, SOCKS_BOUND_ADDRESS, NULL, 0, r[0] + 2);
    return 0;
  case SOCKS_BOUND_ADDRESS:
    t->stage = TUNNEL_DONE;
    return 0;
  default:
    return -1;
  }

  exchange(t, SOCKS_REPLY, t->request, t->request_len, 4);
  return 0;
}

int xHttpTunnelStep(xHttpTunnel_ *t, xTcpConn conn) {
  if (!t || !conn || t->stage == TUNNEL_FAILED) return xTransportResult_Error;
  while (t->stage != TUNNEL_DONE) {
    if (t->remaining) {
      ssize_t n = xTcpConnSend(conn, (const char *)t->pending, t->remaining);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return xTransportResult_WantWrite;
      if (n <= 0) goto fail;
      t->pending += n;
      t->remaining -= (size_t)n;
      if (!t->remaining && t->stage != SOCKS_METHOD) clear_secret(t);
      continue;
    }

    ssize_t n = xTcpConnRecv(conn, t->reply + t->received, t->needed - t->received);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return xTransportResult_WantRead;
    if (n <= 0) goto fail;
    t->received += (size_t)n;
    if (t->received < t->needed) continue;

    if (t->stage == HTTP_CONNECT_REPLY) {
      if (http_reply(t)) goto fail;
      if (t->stage != TUNNEL_DONE && t->header_bytes + t->needed > CONNECT_HEADER_LIMIT) goto fail;
    } else if (socks_reply(t)) {
      goto fail;
    }
  }
  return xTransportResult_Done;

fail:
  t->stage = TUNNEL_FAILED;
  clear_secret(t);
  return xTransportResult_Error;
}
