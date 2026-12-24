/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "client_private.h"

#include <stdlib.h>
#include <string.h>

#include <x/base/time.h>

static void run_scheduled(void *arg) {
  xClient *c = arg;
  c->wake    = NULL;
  xClientRun(c);
}

int xClientSchedule(xClient *c) {
  if (c->closing || c->wake) return 0;
  c->wake = xTimerStart(run_scheduled, c, NULL, 0, 0);
  return c->wake ? 0 : -1;
}

void xClientWake(xClientConn *conn) {
  if (conn->dead || conn->client->closing) return;
  conn->dirty = 1;
  if (xClientSchedule(conn->client))
    xClientConnectionFailed(conn, xHttpClientError_NoMemory, "Cannot schedule connection");
}

void xClientDrain(xClientConn *conn) {
  conn->draining = 1;
}

static int same_string(const char *a, const char *b) {
  return a == b || (a && b && !strcmp(a, b));
}

static int same_proxy(const xHttpProxy_ *a, const xHttpProxy_ *b) {
  if (!a->host || !b->host) return a->host == b->host;
  return a->port == b->port && a->forward == b->forward && a->socks5 == b->socks5 &&
         a->local_dns == b->local_dns && !strcmp(a->host, b->host) &&
         same_string(a->authorization, b->authorization) &&
         a->socks_auth_len == b->socks_auth_len &&
         (!a->socks_auth_len || !memcmp(a->socks_auth, b->socks_auth, a->socks_auth_len));
}

static uint64_t origin_key(const xHttpUrl_ *url) {
  uint64_t hash = UINT64_C(14695981039346656037) ^ (unsigned)url->secure;
  for (const unsigned char *p = (const unsigned char *)url->authority; *p; ++p)
    hash = (hash ^ *p) * UINT64_C(1099511628211);
  return hash ? hash : 1;
}

static xErrno route_for(xClient *c, const xHttpUrl_ *url, xHttpVersion version, xClientRoute **out,
                        unsigned *protocols, int create) {
  *out = NULL;
  if (!version) version = c->conf.http_version;
  if ((unsigned)version > xHttpVersion_H3Only) return xErrno_InvalidArg;
  if (version == xHttpVersion_H3Only) {
    if (!url->secure) return xErrno_InvalidArg;
    if (!xHttpClientSupportsHttp3()) return xErrno_NotSupported;
  }
  xHttpProxy_ proxy;
  if (xHttpProxyParse(&proxy, c->conf.proxy, c->conf.no_proxy, url->host, url->port, url->secure))
    return xErrno_InvalidArg;
  unsigned mask = X_CLIENT_H1;
  if (version == xHttpVersion_H2C) {
    mask = proxy.forward ? 0 : X_CLIENT_H2;
  } else if (!url->secure && version == xHttpVersion_H2 && !proxy.forward) {
    mask |= X_CLIENT_H2;
  } else if (url->secure && version != xHttpVersion_H1) {
    mask |= X_CLIENT_H2;
    if (version == xHttpVersion_H3Only) mask = 0;
    if ((version == xHttpVersion_H3 || version == xHttpVersion_H3Only) &&
        xHttpClientSupportsHttp3() && !proxy.host)
      mask |= X_CLIENT_H3;
  }
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  if (url->secure) mask &= X_CLIENT_H3;
#endif
  *protocols = mask;
  if (!mask) {
    xHttpProxyFree(&proxy);
    return xErrno_NotSupported;
  }

  xList *p;
  xListForEach(p, &c->routes) {
    xClientRoute *route = xContainerOf(p, xClientRoute, link);
    if (url->port == route->port && url->secure == route->secure &&
        !strcmp(url->host, route->host) && same_proxy(&proxy, &route->proxy)) {
      xHttpProxyFree(&proxy);
      *out = route;
      return xErrno_Ok;
    }
  }
  if (!create) {
    xHttpProxyFree(&proxy);
    return xErrno_Ok;
  }
  size_t        len   = strlen(url->host) + 1;
  xClientRoute *route = calloc(1, sizeof(*route) + len);
  if (!route) {
    xHttpProxyFree(&proxy);
    return xErrno_NoMemory;
  }
  memcpy(route->host, url->host, len);
  route->key    = origin_key(url);
  route->secure = url->secure;
  route->port   = url->port;
  route->proxy  = proxy;
  xListInit(&route->pending);
  xListInit(&route->connections);
  xListAddTail(&c->routes, &route->link);
  *out = route;
  return xErrno_Ok;
}

static int has_capacity(xClientConn *conn) {
  return conn->codec && !conn->draining && !conn->dead &&
         conn->count < conn->client->conf.max_concurrent_streams &&
         conn->codec->ops->capacity(conn->codec) > 0;
}

static xClientConn *reusable(xClientRoute *route, unsigned protocols, uint64_t generation) {
  xClientConn *best = NULL;
  xList       *p;
  xListForEach(p, &route->connections) {
    xClientConn *conn = xContainerOf(p, xClientConn, link);
    if (generation && conn->generation != generation) continue;
    if (!(protocols & (1u << conn->version)) || !has_capacity(conn)) continue;
    if (!best || conn->version > best->version ||
        (conn->version == best->version && conn->count < best->count))
      best = conn;
  }
  return best;
}

static void advertise(xClientConn *conn) {
  xHttpPoolHooks *hooks = &conn->client->hooks;
  if (!hooks->session || !conn->version) return;
  int available = has_capacity(conn);
  int idle      = available && !conn->count && !conn->waiters;
  int retired   = conn->dead || conn->draining;
  int state     = retired ? 0 : (available ? 1 : 2);
  if (conn->advertised == state && conn->advertised_idle == idle) return;
  if (!conn->connect_ns) conn->connect_ns = xMonoNs() - conn->dial_started;
  conn->advertised      = state;
  conn->advertised_idle = idle;
  xHttpRouteHint hint   = {conn->route->key, conn->generation, conn->version,
                           conn->protocols,  conn->connect_ns, idle,
                           retired};
  hooks->session(hooks->arg, &hint, available);
}

void xHttpClientSetPoolHooks(xHttpClient client, const xHttpPoolHooks *hooks) {
  xClient *c = client;
  if (c && !c->count && !c->slots && hooks) c->hooks = *hooks;
}

xErrno xHttpClientInspect(xHttpClient client, const char *url, xHttpVersion version,
                          xHttpRouteHint *out) {
  xClient *c = client;
  if (!c || !out) return xErrno_InvalidArg;
  if (c->loop != xEventLoopCurrent()) return xErrno_InvalidContext;
  if (c->closing) return xErrno_InvalidState;
  xHttpUrl_ target;
  if (xHttpUrlParse(&target, url)) return xErrno_InvalidArg;
  xClientRoute *route;
  memset(out, 0, sizeof(*out));
  xErrno rc   = route_for(c, &target, version, &route, &out->protocols, 0);
  out->origin = route ? route->key : origin_key(&target);
  if (route) {
    xClientConn *conn = reusable(route, out->protocols, 0);
    if (conn) {
      out->version    = conn->version;
      out->generation = conn->generation;
    }
  }
  xHttpUrlFree(&target);
  return rc;
}

static void leave_dial(xClientRequest *r) {
  if (!r->dial) return;
  if (!--r->dial->waiters && !r->dial->codec) r->dial->dead = 1;
  r->dial = NULL;
}

static int attach(xClientRequest *r, xClientConn *conn) {
  r->ctx.http_version = conn->version;
  int rc              = conn->codec->ops->submit(conn->codec, &r->stream);
  if (rc) {
    if (rc < 0) {
      xClientFail(&r->stream, xHttpClientError_Send, "Submitting HTTP stream failed");
      xClientDrain(conn);
    }
    return rc;
  }
  leave_dial(r);
  xListDel(&r->link);
  xListAddTail(&conn->streams, &r->link);
  r->conn = conn;
  conn->count++;
  conn->dirty = 1;
  if (r->sse) xClientProgress(r);
  return 0;
}

xErrno xClientRouteRequest(xClientRequest *r, uint64_t generation) {
  xErrno rc =
    route_for(r->client, &r->url, r->conf.http_version, &r->route, &r->protocols, !generation);
  if (rc != xErrno_Ok) return rc;
  if (!r->route) return xErrno_Again;
  if (xClientPrepareFields(r)) return xErrno_InvalidArg;
  if (generation) {
    xClientConn *conn = reusable(r->route, r->protocols, generation);
    if (!conn || conn->version == xHttpVersion_H1) return xErrno_Again;
    int submitted = attach(r, conn);
    if (submitted > 0) return xErrno_Again;
    /* A codec error queues an asynchronous failure, just like local submission. */
    if (submitted < 0) xListAddTail(&r->route->pending, &r->link);
  } else {
    xListAddTail(&r->route->pending, &r->link);
  }
  return xErrno_Ok;
}

void xClientDetach(xClientRequest *r) {
  xListDel(&r->link);
  xListInit(&r->link);
  leave_dial(r);
  xClientConn *conn = r->conn;
  if (conn) {
    if (conn->version == xHttpVersion_H1 && conn->tx_count) {
      /* An unfinished write can reference the caller's request body. */
      conn->draining = 1;
      conn->tx_count = 0;
      conn->tx_want  = 0;
    }
    conn->codec->ops->detach(conn->codec, &r->stream, !r->ended || r->ctx.curl_code);
    --conn->count;
    if (!conn->count) conn->last_used = xMonoMs();
    conn->dirty = 1;
    r->conn     = NULL;
  }
  r->route = NULL;
}

void xClientConnectionFailed(xClientConn *conn, xHttpClientError code, const char *reason) {
  if (conn->dead) return;
  conn->dead = 1;
  if (conn->tcp) xSocketSetMask(xTcpConnSocket(conn->tcp), 0);
  xList *p;
  xListForEach(p, &conn->streams) {
    xClientRequest *r = xContainerOf(p, xClientRequest, link);
    if (!r->ended) xClientFail(&r->stream, code, reason);
  }
  xListForEach(p, &conn->route->pending) {
    xClientRequest *r = xContainerOf(p, xClientRequest, link);
    if (r->dial == conn) xClientFail(&r->stream, code, reason);
  }
  conn->client->again = 1;
}

int xClientAcquire(xClientConn *conn) {
  xClient *c = conn->client;
  if (c->slots >= c->conf.max_connections ||
      conn->route->slots >= c->conf.max_connections_per_origin)
    return 0;
  if (c->hooks.acquire && !c->hooks.acquire(c->hooks.arg, conn->route->key, conn->slots != 0))
    return 0;
  ++conn->slots;
  ++c->slots;
  ++conn->route->slots;
  return 1;
}

void xClientRelease(xClientConn *conn) {
  xClient *c = conn->client;
  --conn->slots;
  --c->slots;
  --conn->route->slots;
  if (c->hooks.release) c->hooks.release(c->hooks.arg, conn->route->key);
}

static void dispose(xClientConn *conn) {
  conn->dead = 1;
  advertise(conn);
  xListDel(&conn->link);
  xClientDisconnect(conn);
  while (conn->slots)
    xClientRelease(conn);
  free(conn);
}

static int retire_idle(xClient *c, uint64_t origin, const xClientRequest *waiting,
                       uint64_t generation) {
  xClientConn *oldest = NULL;
  xList       *p, *q;
  xListForEach(p, &c->routes) {
    xClientRoute *route = xContainerOf(p, xClientRoute, link);
    if (origin && route->key != origin) continue;
    xListForEach(q, &route->connections) {
      xClientConn *conn = xContainerOf(q, xClientConn, link);
      if (conn->count || conn->waiters || !conn->codec || conn->dead) continue;
      if (generation && conn->generation != generation) continue;
      /* A peer may temporarily deny all new streams. Keep a compatible
       * connection so its next SETTINGS or MAX_STREAMS can unblock us. */
      if (waiting && route == waiting->route && (waiting->protocols & (1u << conn->version)))
        continue;
      if (!oldest || conn->last_used < oldest->last_used) oldest = conn;
    }
  }
  if (!oldest) return 0;
  dispose(oldest);
  return 1;
}

void xHttpClientPoolWake(xHttpClient client, uint64_t reclaim_generation) {
  xClient *c = client;
  if (!c || c->closing || c->loop != xEventLoopCurrent()) return;
  if (reclaim_generation && !c->running) retire_idle(c, 0, NULL, reclaim_generation);
  xClientSchedule(c);
}

static int dispatch_request(xClientRequest *r) {
  xClient      *c     = r->client;
  xClientRoute *route = r->route;
  if (r->stream.finished) return 0;
  if (r->dial) {
    if (!r->dial->codec) return 0;
    leave_dial(r);
  }
  xClientConn *conn = reusable(route, r->protocols, 0);
  if (conn && conn->version == xHttpVersion_H1 && conn->last_used) {
    /* FIN or unsolicited data can arrive between the last idle read and
     * dispatch, before the loop reports readiness. Check while the previous
     * exchange is detached so even an upload can still pick a fresh socket. */
    conn->events |= xEvent_Read;
    xClientDrive(conn);
    if (conn->dead || conn->draining) return 1;
  }
  if (conn && attach(r, conn) <= 0) return 1;

  /* Coalesce handshakes that may negotiate a multiplexed session. Plain
   * H1 requests can start independent connections immediately. */
  if (r->protocols & (X_CLIENT_H2 | X_CLIENT_H3)) {
    xList *p;
    xListForEach(p, &route->connections) {
      conn = xContainerOf(p, xClientConn, link);
      if (!conn->codec && !conn->dead && conn->protocols == r->protocols) {
        ++conn->waiters;
        r->dial = conn;
        return 0;
      }
    }
  }
  if (route->slots >= c->conf.max_connections_per_origin && !retire_idle(c, route->key, r, 0))
    return 0;
  if (c->slots >= c->conf.max_connections && !retire_idle(c, 0, r, 0)) return 0;
  conn = calloc(1, sizeof(*conn));
  if (!conn) {
    xClientFail(&r->stream, xHttpClientError_NoMemory, "Cannot allocate connection");
    return 0;
  }
  conn->client = c;
  conn->route  = route;
  if (!xClientAcquire(conn)) {
    free(conn);
    return 0;
  }
  conn->generation = ++c->generation;
  conn->protocols  = r->protocols;
  if (c->hooks.session) conn->dial_started = xMonoNs();
  conn->waiters = 1;
  r->dial       = conn;
  xListInit(&conn->streams);
  xListAddTail(&route->connections, &conn->link);
  xClientConnect(conn, r->connect_timeout);
  return 1;
}

static void idle_expired(void *arg) {
  xClient *c = arg;
  c->idle    = NULL;
  xClientRun(c);
}

static void drive_routes(xClient *c) {
  xList   *p, *q, *next, *following;
  uint64_t now   = xMonoMs();
  uint64_t idle  = (uint64_t)c->conf.idle_timeout_ms;
  uint64_t delay = 0;
  xListForEachSafe(p, next, &c->routes) {
    xClientRoute *route = xContainerOf(p, xClientRoute, link);
    xListForEachSafe(q, following, &route->connections) {
      xClientConn *conn = xContainerOf(q, xClientConn, link);
      if (conn->dirty && !conn->dead) {
        conn->dirty = 0;
        xClientDrive(conn);
        if (c->closing) return;
      }
      advertise(conn);
      if (conn->count || conn->waiters) continue;
      uint64_t age = now > conn->last_used ? now - conn->last_used : 0;
      if (conn->draining || conn->dead || !conn->codec || age >= idle) {
        dispose(conn);
        c->again = 1;
      } else if (!delay || idle - age < delay) {
        delay = idle - age;
      }
    }
    if (xListEmpty(&route->pending) && xListEmpty(&route->connections)) {
      xListDel(p);
      xHttpProxyFree(&route->proxy);
      free(route);
    }
  }
  if (delay && !c->idle) c->idle = xTimerStart(idle_expired, c, NULL, delay, 0);
}

/* Give each origin an opportunity before assigning a second slot. Once a
 * handshake is in progress remember every waiter, so cancelling the first
 * request cannot abort the others' connection. */
static void assign_pending(xClient *c) {
  xList *p, *q, *next;
  xList *last_served = NULL;
  xListForEach(p, &c->routes) {
    xClientRoute *route = xContainerOf(p, xClientRoute, link);
    xListForEachSafe(q, next, &route->pending) {
      xClientRequest *r = xContainerOf(q, xClientRequest, link);
      if (dispatch_request(r)) {
        last_served = p;
        c->again    = 1;
        break;
      }
      if (!r->dial && !r->stream.finished) break;
    }
  }
  if (last_served && last_served != c->routes.prev) {
    xListDel(last_served);
    xListAddTail(&c->routes, last_served);
  }
}

static void shutdown_client(xClient *c) {
  while (!xListEmpty(&c->requests)) {
    xClientRequest *r = xContainerOf(c->requests.next, xClientRequest, all);
    if (!r->stream.finished)
      xClientFail(&r->stream, xHttpClientError_Aborted, "Request aborted: client destroyed");
    xClientFinish(r);
  }
  while (!xListEmpty(&c->routes)) {
    xClientRoute *route = xContainerOf(c->routes.next, xClientRoute, link);
    while (!xListEmpty(&route->connections))
      dispose(xContainerOf(route->connections.next, xClientConn, link));
    xListDel(&route->link);
    xHttpProxyFree(&route->proxy);
    free(route);
  }
  xClientFree(c);
}

void xClientRun(xClient *c) {
  if (c->running) {
    c->again = 1;
    return;
  }
  c->running      = 1;
  unsigned budget = 128;
  do {
    c->again = 0;
    while (!c->closing && !xListEmpty(&c->completed)) {
      xClientRequest *r = xContainerOf(c->completed.next, xClientRequest, completed);
      xClientFinish(r);
    }
    if (!c->closing) drive_routes(c);
    if (c->closing) {
      shutdown_client(c);
      return;
    }
    if (xListEmpty(&c->completed)) assign_pending(c);
    if (!--budget && c->again) {
      if (!xClientSchedule(c)) break;
      budget = 128;
    }
  } while (c->again);
  c->running = 0;
}
