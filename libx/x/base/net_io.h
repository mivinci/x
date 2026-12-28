/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * net_io.h - Socket operations shared by libx and libx++.
 */

#ifndef XBASE_NET_IO_H
#define XBASE_NET_IO_H

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <x/base/base.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#include <x/sim/socket.h>
#endif

/* Virtual listeners must not change the host process's signal disposition. */
XCAPI_INLINE(void) xNetIgnoreSigPipe(void) {
#if X_SIMULATION
  if (xSimCurrent()) return;
#endif
  signal(SIGPIPE, SIG_IGN);
}

/* Only creation consults the current loop. A socket can outlive that
 * binding, and a native descriptor stays native inside a simulation. */
XCAPI_INLINE(int) xNetSocket(int family, int type, int protocol) {
#if X_SIMULATION
  if (xSimCurrent()) {
    /* Virtual sockets are always nonblocking and never inherited. */
#ifdef SOCK_NONBLOCK
    type &= ~SOCK_NONBLOCK;
#endif
#ifdef SOCK_CLOEXEC
    type &= ~SOCK_CLOEXEC;
#endif
    return xSimSocket(family, type, protocol);
  }
#endif
  return socket(family, type, protocol);
}

/* Accepted descriptors need close-on-exec before handoff. The receiving
 * loop enables nonblocking I/O when it adopts the descriptor. */
XCAPI_INLINE(int) xNetPrepareSocket(int fd, bool nonblocking) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return 0;
#endif
  if (nonblocking) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
  }
  int fdflags = fcntl(fd, F_GETFD, 0);
  if (fdflags < 0) return -1;
  return fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
}

XCAPI_INLINE(int) xNetBind(int fd, const struct sockaddr *addr, socklen_t len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimBind(fd, addr, len);
#endif
  return bind(fd, addr, len);
}

XCAPI_INLINE(int) xNetListen(int fd, int backlog) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimListen(fd, backlog);
#endif
  return listen(fd, backlog);
}

XCAPI_INLINE(int) xNetAccept(int fd, struct sockaddr *addr, socklen_t *len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimAccept(fd, addr, len);
#endif
  return accept(fd, addr, len);
}

XCAPI_INLINE(int) xNetConnect(int fd, const struct sockaddr *addr, socklen_t len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimConnect(fd, addr, len);
#endif
  return connect(fd, addr, len);
}

XCAPI_INLINE(int) xNetGetSockName(int fd, struct sockaddr *addr, socklen_t *len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimGetSockName(fd, addr, len);
#endif
  return getsockname(fd, addr, len);
}

XCAPI_INLINE(int) xNetGetPeerName(int fd, struct sockaddr *addr, socklen_t *len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimGetPeerName(fd, addr, len);
#endif
  return getpeername(fd, addr, len);
}

XCAPI_INLINE(int) xNetGetSockOpt(int fd, int level, int option, void *value, socklen_t *len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimGetSockOpt(fd, level, option, value, len);
#endif
  return getsockopt(fd, level, option, value, len);
}

XCAPI_INLINE(int) xNetSetSockOpt(int fd, int level, int option, const void *value, socklen_t len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimSetSockOpt(fd, level, option, value, len);
#endif
  return setsockopt(fd, level, option, value, len);
}

XCAPI_INLINE(int) xNetShutdown(int fd, int how) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimShutdown(fd, how);
#endif
  return shutdown(fd, how);
}

XCAPI_INLINE(int) xNetClose(int fd) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimClose(fd);
#endif
  return close(fd);
}

XCAPI_INLINE(ssize_t) xNetSend(int fd, const void *buf, size_t len, int flags) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimSend(fd, buf, len, flags);
#endif
  return send(fd, buf, len, flags);
}

XCAPI_INLINE(ssize_t) xNetRecv(int fd, void *buf, size_t len, int flags) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimRecv(fd, buf, len, flags);
#endif
  return recv(fd, buf, len, flags);
}

XCAPI_INLINE(ssize_t)
xNetSendTo(int fd, const void *buf, size_t len, int flags, const struct sockaddr *dest,
           socklen_t destlen) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimSendTo(fd, buf, len, flags, dest, destlen);
#endif
  return sendto(fd, buf, len, flags, dest, destlen);
}

XCAPI_INLINE(ssize_t)
xNetRecvFrom(int fd, void *buf, size_t len, int flags, struct sockaddr *src, socklen_t *srclen) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimRecvFrom(fd, buf, len, flags, src, srclen);
#endif
  return recvfrom(fd, buf, len, flags, src, srclen);
}

XCAPI_INLINE(ssize_t) xNetRead(int fd, void *buf, size_t len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimRecv(fd, buf, len, 0);
#endif
  return read(fd, buf, len);
}

XCAPI_INLINE(ssize_t) xNetWrite(int fd, const void *buf, size_t len) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimSend(fd, buf, len, 0);
#endif
  return write(fd, buf, len);
}

XCAPI_INLINE(ssize_t) xNetWritev(int fd, const struct iovec *iov, int iovcnt) {
#if X_SIMULATION
  if (xSimIsFd(fd)) return xSimWritev(fd, iov, iovcnt);
#endif
  return writev(fd, iov, iovcnt);
}

#endif /* XBASE_NET_IO_H */
