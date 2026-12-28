/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * dns.h - Asynchronous DNS resolution
 */

#ifndef XNET_DNS_H
#define XNET_DNS_H

#include <netdb.h>
#include <sys/socket.h>

#include <x/base/base.h>
#include <x/base/error.h>
#include <x/base/event.h>

/**
 * @brief A single resolved address entry (linked list node).
 */
XDEF_STRUCT(xDnsAddr) {
  struct sockaddr_storage addr;     /**< Resolved socket address              */
  socklen_t               addrlen;  /**< Length of the address            */
  int                     family;   /**< Address family (AF_INET / AF_INET6) */
  int                     socktype; /**< Socket type (SOCK_STREAM / SOCK_DGRAM) */
  int                     protocol; /**< Protocol (IPPROTO_TCP / IPPROTO_UDP) */
  xDnsAddr               *next;     /**< Next address in the list, or NULL */
};

/**
 * @brief DNS resolution result.
 *
 * On success, `error` is xErrno_Ok and `addrs` points to a linked list
 * of resolved addresses. On failure, `error` is set and `addrs` is NULL.
 */
XDEF_STRUCT(xDnsResult) {
  xErrno    error; /**< xErrno_Ok on success, or an error code */
  xDnsAddr *addrs; /**< Linked list of resolved addresses, or NULL */
};

/**
 * @brief Opaque handle to a pending DNS query.
 *
 * Returned by xDnsResolve(). Can be passed to xDnsCancel() to cancel
 * the query before the callback fires.
 */
XDEF_HANDLE(xDnsQuery);

/**
 * @brief Callback invoked when DNS resolution completes.
 *
 * Always called on the event loop thread. The callee takes ownership of
 * `result` and must call xDnsResultFree() when done.
 *
 * @param result  The resolution result, or NULL if allocation failed.
 * @param arg     User-provided argument from xDnsResolve().
 */
typedef void (*xDnsCallback)(xDnsResult *result, void *arg);
typedef void (*xDnsCancelFunc)(void *arg);

/**
 * @brief Asynchronously resolve a hostname to one or more addresses.
 *
 * The loop runs getaddrinfo() on a worker and delivers the result on the
 * loop thread. A simulated loop captures one address or error at submission
 * and delivers it asynchronously after the configured DNS delay. Simulated
 * services must be decimal ports in the range 0 to 65535 or NULL.
 *
 * Call with the owning event loop entered. Hostname and service are copied.
 *
 * @param hostname  Hostname to resolve (must not be NULL or empty).
 * @param service   Service name or port string, or NULL for address-only.
 * @param hints     Optional addrinfo hints (family, socktype, etc.).
 *                  If NULL, defaults to AF_UNSPEC + SOCK_STREAM.
 * @param callback  Completion callback (must not be NULL).
 * @param arg       Argument forwarded to callback.
 * @return          A query handle, or NULL if submission failed.
 */
XCAPI(xDnsQuery) xDnsResolve(const char *hostname, const char *service,
                             const struct addrinfo *hints, xDnsCallback callback, void *arg);

/**
 * @brief Resolve with cleanup for cancellation and loop destruction.
 *
 * After successful submission the loop invokes exactly one of callback
 * or on_cancel (when supplied). A NULL return leaves arg with the caller.
 * Cancellation cleanup runs asynchronously on the owning loop, including
 * during loop destruction.
 */
XCAPI(xDnsQuery) xDnsResolveManaged(const char *hostname, const char *service,
                                    const struct addrinfo *hints, xDnsCallback callback,
                                    xDnsCancelFunc on_cancel, void *arg);

/**
 * @brief Cancel a pending DNS query.
 *
 * Call on the submitting loop before completion to suppress callback.
 * The handle expires on cancellation, callback entry or loop destruction.
 *
 * @param query  Query handle returned by xDnsResolve(), or NULL.
 */
XCAPI(void) xDnsCancel(xDnsQuery query);

/**
 * @brief Free a DNS resolution result.
 *
 * Releases all memory associated with the result, including the address
 * list. Passing NULL is safe (no-op).
 *
 * @param result  Result to free, or NULL.
 */
XCAPI(void) xDnsResultFree(xDnsResult *result);

#endif /* XNET_DNS_H */
