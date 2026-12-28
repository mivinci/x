/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * dns.c - Asynchronous DNS resolution
 */

#include "dns.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

/* ───────────────────── Internal types ───────────────────── */

/**
 * @brief Internal request state, shared between the submitting thread,
 *        the worker thread, and the done callback.
 */
struct xDnsRequest_ {
  /* Inputs (immutable after creation) */
  char           *hostname;
  char           *service;
  struct addrinfo hints;

  /* Callbacks and context owned by the submitting loop. */
  xDnsCallback   callback;
  xDnsCancelFunc on_cancel;
  void          *arg;

  /* Work handle for xWorkCancel() */
  xWork work;

#if X_SIMULATION
  xEventLoop  sim_loop;
  xTimer      timer;
  xDnsResult *result;
#endif
};

/* ───────────────────── Error mapping ───────────────────── */

/**
 * @brief Map getaddrinfo EAI_* error codes to xErrno.
 */
static xErrno eai_to_xerrno(int eai) {
  switch (eai) {
  case 0:
    return xErrno_Ok;
  case EAI_NONAME:
    return xErrno_DnsNotFound;
  case EAI_AGAIN:
    return xErrno_DnsTempFail;
  case EAI_MEMORY:
    return xErrno_NoMemory;
  default:
    return xErrno_DnsError;
  }
}

/* ───────────────────── Result helpers ───────────────────── */

/**
 * @brief Build an xDnsResult from a getaddrinfo result chain.
 *
 * On success, returns a heap-allocated xDnsResult with error == xErrno_Ok
 * and a linked list of xDnsAddr nodes. On failure (OOM while building the
 * list), returns a result with error == xErrno_NoMemory and addrs == NULL.
 */
static xDnsResult *result_from_addrinfo(struct addrinfo *res) {
  xDnsResult *result = (xDnsResult *)calloc(1, sizeof(*result));
  if (!result) return NULL;

  result->error = xErrno_Ok;
  result->addrs = NULL;

  xDnsAddr **tail = &result->addrs;

  for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
    xDnsAddr *node = (xDnsAddr *)calloc(1, sizeof(*node));
    if (!node) {
      /* OOM: free what we've built so far */
      xDnsResultFree(result);
      xDnsResult *err_result = (xDnsResult *)calloc(1, sizeof(*err_result));
      if (err_result) {
        err_result->error = xErrno_NoMemory;
        err_result->addrs = NULL;
      }
      return err_result;
    }

    memcpy(&node->addr, ai->ai_addr, ai->ai_addrlen);
    node->addrlen  = ai->ai_addrlen;
    node->family   = ai->ai_family;
    node->socktype = ai->ai_socktype;
    node->protocol = ai->ai_protocol;
    node->next     = NULL;

    *tail = node;
    tail  = &node->next;
  }

  return result;
}

/**
 * @brief Build an error-only xDnsResult (no addresses).
 */
static xDnsResult *result_error(xErrno err) {
  xDnsResult *result = (xDnsResult *)calloc(1, sizeof(*result));
  if (!result) return NULL;
  result->error = err;
  result->addrs = NULL;
  return result;
}

/* ───────────────────── IP literal detection ───────────────────── */

static int is_ip_literal(const char *hostname) {
  unsigned char buf[sizeof(struct in6_addr)];
  return inet_pton(AF_INET, hostname, buf) == 1 || inet_pton(AF_INET6, hostname, buf) == 1;
}

/* ───────────────────── Thread-pool callbacks ───────────────────── */

/**
 * @brief Worker function executed on a thread-pool thread.
 *
 * Calls getaddrinfo() and converts the result to an xDnsResult.
 * The returned pointer is passed as `result` to the done callback.
 */
static void *dns_work_fn(void *arg) {
  struct xDnsRequest_ *req = (struct xDnsRequest_ *)arg;

  /* Detect IP literals and set AI_NUMERICHOST to avoid DNS lookup */
  if (is_ip_literal(req->hostname)) req->hints.ai_flags |= AI_NUMERICHOST;

  struct addrinfo *res = NULL;
  int              eai = getaddrinfo(req->hostname, req->service, &req->hints, &res);

  xDnsResult *result;
  if (eai != 0) {
    result = result_error(eai_to_xerrno(eai));
  } else {
    result = result_from_addrinfo(res);
    freeaddrinfo(res);
    if (!result) {
      result = result_error(xErrno_NoMemory);
    }
  }

  return (void *)result;
}

/**
 * @brief Done callback invoked on the event loop thread.
 */
static void dns_done_fn(void *arg, void *work_result) {
  struct xDnsRequest_ *req    = (struct xDnsRequest_ *)arg;
  xDnsResult          *result = (xDnsResult *)work_result;

  if (!result) result = result_error(xErrno_NoMemory);
  req->callback(result, req->arg);

  free(req->hostname);
  free(req->service);
  free(req);
}

/**
 * @brief Cancel cleanup — frees worker-allocated result and req.
 *
 * Called on the event loop thread after the worker finishes (or
 * immediately if the task was cancelled before it started).  This
 * is the ONLY place req should be freed when cancelled — freeing it
 * synchronously in xDnsCancel would race with the worker thread.
 */
static void dns_on_cancel(void *arg, void *result) {
  struct xDnsRequest_ *req = (struct xDnsRequest_ *)arg;
  if (result) xDnsResultFree((xDnsResult *)result);
  if (req->on_cancel) req->on_cancel(req->arg);
  free(req->hostname);
  free(req->service);
  free(req);
}

#if X_SIMULATION
/* Snapshot the answer at submission. Only the managed timer delivers it, even at zero delay. */
static xDnsResult *sim_resolve(const char *hostname, const char *service,
                               const struct addrinfo *hints, uint64_t *delay_ms) {
  struct sockaddr_storage address;
  struct addrinfo         ai = {0};
  xErrno err = xSimResolve(hostname, hints->ai_family, &address, &ai.ai_addrlen, delay_ms);
  if (err != xErrno_Ok) return result_error(err);

  if (hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET && hints->ai_family != AF_INET6)
    return result_error(xErrno_DnsError);
  if ((hints->ai_flags & AI_NUMERICHOST) && !is_ip_literal(hostname))
    return result_error(xErrno_DnsNotFound);

  ai.ai_socktype = hints->ai_socktype;
  if (!ai.ai_socktype)
    ai.ai_socktype = hints->ai_protocol == IPPROTO_UDP ? SOCK_DGRAM : SOCK_STREAM;
  if (ai.ai_socktype != SOCK_STREAM && ai.ai_socktype != SOCK_DGRAM)
    return result_error(xErrno_DnsError);
  ai.ai_protocol = ai.ai_socktype == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP;
  if (hints->ai_protocol && hints->ai_protocol != ai.ai_protocol)
    return result_error(xErrno_DnsError);

  unsigned port = 0;
  if (service && !*service) return result_error(xErrno_DnsError);
  for (const char *p = service; p && *p; ++p) {
    if (*p < '0' || *p > '9')
      return result_error(hints->ai_flags & AI_NUMERICSERV ? xErrno_DnsNotFound : xErrno_DnsError);
    port = port * 10 + (unsigned)(*p - '0');
    if (port > UINT16_MAX) return result_error(xErrno_DnsError);
  }

  ai.ai_family = address.ss_family;
  ai.ai_addr   = (struct sockaddr *)&address;
  if (ai.ai_family == AF_INET)
    ((struct sockaddr_in *)&address)->sin_port = htons((uint16_t)port);
  else if (ai.ai_family == AF_INET6)
    ((struct sockaddr_in6 *)&address)->sin6_port = htons((uint16_t)port);
  else
    return result_error(xErrno_DnsError);
  return result_from_addrinfo(&ai);
}

static void sim_cancel(void *arg) {
  struct xDnsRequest_ *req = arg;
  dns_on_cancel(req, req->result);
}

static void sim_done(void *arg) {
  struct xDnsRequest_ *req = arg;
  if (req->callback)
    dns_done_fn(req, req->result);
  else
    sim_cancel(req);
}

static void sim_stop_timer(void *arg) {
  xTimerStop((xTimer)arg);
}
#endif

/* ───────────────────── Public API ───────────────────── */

xDnsQuery xDnsResolve(const char *hostname, const char *service, const struct addrinfo *hints,
                      xDnsCallback callback, void *arg) {
  return xDnsResolveManaged(hostname, service, hints, callback, NULL, arg);
}

xDnsQuery xDnsResolveManaged(const char *hostname, const char *service,
                             const struct addrinfo *hints, xDnsCallback callback,
                             xDnsCancelFunc on_cancel, void *arg) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || !hostname || !hostname[0] || !callback) {
    return NULL;
  }

  struct xDnsRequest_ *req = (struct xDnsRequest_ *)calloc(1, sizeof(*req));
  if (!req) return NULL;

  if (hints) {
    req->hints = *hints;
  } else {
    /* Default hints: AF_UNSPEC + SOCK_STREAM */
    memset(&req->hints, 0, sizeof(req->hints));
    req->hints.ai_family   = AF_UNSPEC;
    req->hints.ai_socktype = SOCK_STREAM;
  }

  req->callback  = callback;
  req->on_cancel = on_cancel;
  req->arg       = arg;

#if X_SIMULATION
  if (xSimCurrent()) {
    uint64_t delay_ms = 0;
    req->sim_loop     = loop;
    req->result       = sim_resolve(hostname, service, &req->hints, &delay_ms);
    req->timer        = xTimerStartManaged(sim_done, req, sim_cancel, delay_ms, 0);
    if (req->timer) return (xDnsQuery)req;
    xDnsResultFree(req->result);
    goto fail;
  }
#endif

  req->hostname = strdup(hostname);
  if (!req->hostname) goto fail;

  if (service) {
    req->service = strdup(service);
    if (!req->service) goto fail;
  }

  req->work = xWorkSubmit(NULL, dns_work_fn, dns_done_fn, dns_on_cancel, req);
  if (!req->work) goto fail;

  return (xDnsQuery)req;

fail:
  if (req) {
    free(req->hostname);
    free(req->service);
    free(req);
  }
  return NULL;
}

void xDnsCancel(xDnsQuery query) {
  xEventLoop loop = xEventLoopCurrent();
  if (!loop || !query) return;

  struct xDnsRequest_ *req = (struct xDnsRequest_ *)query;

#if X_SIMULATION
  if (req->sim_loop) {
    if (req->sim_loop != loop) return;
    /* A synchronous stop would reenter callers holding the query lock.
     * Suppress delivery now and post only the stable timer id. If expiry
     * wins or posting fails, the timer still owns cancellation cleanup. */
    req->callback = NULL;
    xEventLoopPost(loop, sim_stop_timer, req->timer);
    return;
  }
#endif

  /* Mark the work as cancelled.  req is freed by dns_on_cancel (or
   * dns_done_fn if the work already completed) on the event loop thread
   * — NOT here, because the worker thread may still be accessing it. */
  xWorkCancel(req->work);
}

void xDnsResultFree(xDnsResult *result) {
  if (!result) return;

  xDnsAddr *addr = result->addrs;
  while (addr) {
    xDnsAddr *next = addr->next;
    free(addr);
    addr = next;
  }
  free(result);
}
