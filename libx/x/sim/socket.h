/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * socket.h - Nonblocking sockets in a simulation.
 */

#ifndef XSIM_SOCKET_H
#define XSIM_SOCKET_H

#include <x/base/base.h>

#if X_SIMULATION

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

/* Descriptors retain their identity even during teardown outside the creating loop. */
static inline bool xSimIsFd(int fd) {
  return fd >= 0x40000000;
}

/* POSIX return values and errno. The caller owns each descriptor returned by
 * socket or accept until it closes it or hands it to an xSocket. */
XCAPI(int)     xSimSocket(int family, int type, int protocol);
XCAPI(int)     xSimBind(int fd, const struct sockaddr *addr, socklen_t len);
XCAPI(int)     xSimListen(int fd, int backlog);
XCAPI(int)     xSimAccept(int fd, struct sockaddr *addr, socklen_t *len);
XCAPI(int)     xSimConnect(int fd, const struct sockaddr *addr, socklen_t len);
XCAPI(int)     xSimGetSockName(int fd, struct sockaddr *addr, socklen_t *len);
XCAPI(int)     xSimGetPeerName(int fd, struct sockaddr *addr, socklen_t *len);
XCAPI(int)     xSimGetSockOpt(int fd, int level, int option, void *value, socklen_t *len);
XCAPI(int)     xSimSetSockOpt(int fd, int level, int option, const void *value, socklen_t len);
XCAPI(int)     xSimShutdown(int fd, int how);
XCAPI(int)     xSimClose(int fd);
XCAPI(ssize_t) xSimSend(int fd, const void *buf, size_t len, int flags);
XCAPI(ssize_t) xSimRecv(int fd, void *buf, size_t len, int flags);
XCAPI(ssize_t) xSimSendTo(int fd, const void *buf, size_t len, int flags,
                          const struct sockaddr *dest, socklen_t destlen);
XCAPI(ssize_t) xSimRecvFrom(int fd, void *buf, size_t len, int flags, struct sockaddr *src,
                            socklen_t *srclen);
XCAPI(ssize_t) xSimWritev(int fd, const struct iovec *iov, int iovcnt);

#endif /* X_SIMULATION */
#endif /* XSIM_SOCKET_H */
