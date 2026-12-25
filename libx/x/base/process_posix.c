/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <x/base/process.h>

#ifndef _WIN32

#ifdef __APPLE__
#include <crt_externs.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef X_HAS_KQUEUE
#include "event_private.h"
#endif
#include "process_private.h"

#ifndef __APPLE__
extern char **environ;
#endif

// A caller can restore a closed standard stream immediately after spawn.
// Neither a pipe end nor the exit watch may occupy that descriptor.
static int move_above_stdio(int *fd) {
  if (*fd >= 3) return 0;
  int copy = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
  if (copy < 0) return -1;
  close(*fd);
  *fd = copy;
  return 0;
}

void xChildWatchStop(xChildWatch *watch) {
  if (watch->source) {
    xEventDel(watch->source);
    watch->source = NULL;
    if (watch->pidfd >= 0) close(watch->pidfd);
  }
  if (watch->timer) {
    xTimerStop(watch->timer);
    watch->timer = NULL;
  }
}

static void collect_child(xChildWatch *watch, int flags) {
  int   status;
  pid_t pid;
  do {
    pid = waitpid(watch->pid, &status, flags);
  } while (pid < 0 && errno == EINTR);
  if (!pid) return;

  xProcessStatus result = {0};
  if (pid < 0)
    result.error = errno;
  else if (WIFSIGNALED(status))
    result.signal = WTERMSIG(status);
  else if (WIFEXITED(status))
    result.code = WEXITSTATUS(status);
  xChildWatchStop(watch);
  watch->callback(watch->arg, &result);
}

#if defined(X_HAS_KQUEUE) || defined(SYS_pidfd_open)
static void child_exited(int fd, xEventMask mask, void *arg) {
  (void)fd;
  (void)mask;
  // Both NOTE_EXIT and a readable pidfd identify a terminated child.
  collect_child(arg, 0);
}
#endif

static void check_child(void *arg) {
  collect_child(arg, WNOHANG);
}

xErrno xChildWatchStart(xChildWatch *watch, pid_t pid, xChildExitFunc callback, void *arg) {
  watch->pid      = pid;
  watch->pidfd    = -1;
  watch->callback = callback;
  watch->arg      = arg;
#ifdef X_HAS_KQUEUE
  watch->source = kq_watch_child(xEventLoopCurrent(), pid, child_exited, watch);
#elif defined(SYS_pidfd_open)
  int fd = (int)syscall(SYS_pidfd_open, pid, 0);
  if (fd >= 0) {
    if (move_above_stdio(&fd) == 0) watch->source = xEventAdd(fd, xEvent_Read, child_exited, watch);
    if (watch->source)
      watch->pidfd = fd;
    else
      close(fd);
  }
#endif
  if (watch->source) return xErrno_Ok;

  // A fast exit can beat registration. Check on the next turn, and keep
  // polling only on systems without working child notifications.
  watch->timer = xTimerStart(check_child, watch, NULL, 0, 10);
  return watch->timer ? xErrno_Ok : xErrno_NoMemory;
}

struct xProcess_ {
  xChildWatch       watch;
  xProcessReadyFunc ready;
  xProcessExitFunc  exit;
  void             *arg;
  int               fd[3];
  xEventSource      sources[3];
  int               remaining[3];
  int               exited;
};

static void disarm(struct xProcess_ *p, int i) {
  if (p->sources[i]) {
    xEventDel(p->sources[i]);
    p->sources[i] = NULL;
  }
}

void xProcessClosePipe(xProcess process, xProcessPipe pipe) {
  struct xProcess_ *p = process;
  if (!p || pipe < 0 || pipe > 2 || p->fd[pipe] < 0) return;
  disarm(p, pipe);
  close(p->fd[pipe]);
  p->fd[pipe] = -1;
}

static void on_exit_status(void *arg, const xProcessStatus *status) {
  struct xProcess_ *p = arg;
  p->exited           = 1;
  xProcessClosePipe(p, xProcessPipe_Stdin);
  // Freeze the amount still readable. A descendant may hold the pipe
  // open or keep writing forever after the direct child has exited.
  for (int i = 1; i <= 2; ++i) {
    disarm(p, i);
    if (p->fd[i] < 0) continue;
    int rc;
    do {
      rc = ioctl(p->fd[i], FIONREAD, &p->remaining[i]);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) p->remaining[i] = -errno;
  }
  p->exit(p, status, p->arg);
}

static void on_ready(int fd, xEventMask mask, void *arg) {
  (void)mask;
  struct xProcess_ *p = arg;
  for (int i = 0; i < 3; ++i) {
    if (p->fd[i] != fd) continue;
    disarm(p, i);
    p->ready(p, i, p->arg);
    return;
  }
}

static xErrno arm(struct xProcess_ *p, int i) {
  if (!p->sources[i]) {
    p->sources[i] = xEventAdd(p->fd[i], i ? xEvent_Read : xEvent_Write, on_ready, p);
    if (!p->sources[i]) return xErrno_SysError;
  }
  return xErrno_Again;
}

xErrno xProcessRead(xProcess process, xProcessPipe pipe, void *data, size_t size, size_t *count) {
  struct xProcess_ *p = process;
  if (!p || !count || (!data && size) || pipe < 1 || pipe > 2) return xErrno_InvalidArg;
  *count = 0;
  if (p->fd[pipe] < 0) return xErrno_InvalidState;
  if (p->exited) {
    if (p->remaining[pipe] < 0) {
      errno = -p->remaining[pipe];
      return xErrno_SysError;
    }
    if (size > (size_t)p->remaining[pipe]) size = (size_t)p->remaining[pipe];
  }
  if (!size) return xErrno_Ok;
  ssize_t n;
  do {
    n = read(p->fd[pipe], data, size);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK) return xErrno_SysError;
    return p->exited ? xErrno_Ok : arm(p, pipe);
  }
  *count = (size_t)n;
  if (p->exited && p->remaining[pipe] > 0) p->remaining[pipe] -= (int)n;
  return xErrno_Ok;
}

static ssize_t write_stdin(int fd, const void *data, size_t size) {
#ifndef F_SETNOSIGPIPE
  // Only consume SIGPIPE generated by this write. A host application's
  // signal handler and any previously pending signal belong to the host.
  sigset_t blocked, previous, pending;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGPIPE);
  int rc = pthread_sigmask(SIG_BLOCK, &blocked, &previous);
  if (rc) {
    errno = rc;
    return -1;
  }
  int already_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE);
#endif
  ssize_t n;
  do {
    n = write(fd, data, size);
  } while (n < 0 && errno == EINTR);
#ifndef F_SETNOSIGPIPE
  int saved = errno;
  if (n < 0 && saved == EPIPE && !already_pending) {
    struct timespec zero = {0, 0};
    while (sigtimedwait(&blocked, NULL, &zero) < 0 && errno == EINTR)
      ;
  }
  pthread_sigmask(SIG_SETMASK, &previous, NULL);
  errno = saved;
#endif
  return n;
}

xErrno xProcessWrite(xProcess process, const void *data, size_t size, size_t *count) {
  struct xProcess_ *p = process;
  if (!p || !count || (!data && size)) return xErrno_InvalidArg;
  *count = 0;
  if (p->fd[0] < 0) return xErrno_InvalidState;
  if (!size) return xErrno_Ok;
  ssize_t n = write_stdin(p->fd[0], data, size);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) return arm(p, 0);
    return xErrno_SysError;
  }
  *count = (size_t)n;
  return xErrno_Ok;
}

static int create_pipe(int ends[2]) {
#ifdef __linux__
  if (pipe2(ends, O_CLOEXEC) < 0) return errno;
#else
  if (pipe(ends) < 0) return errno;
#endif
  for (int i = 0; i < 2; ++i) {
    if (move_above_stdio(&ends[i]) < 0) goto fail;
#ifndef __linux__
    if (fcntl(ends[i], F_SETFD, FD_CLOEXEC) < 0) goto fail;
#endif
  }
  return 0;
fail: {
  int error = errno;
  close(ends[0]);
  close(ends[1]);
  return error;
}
}

static int setup_stdio(posix_spawn_file_actions_t *actions, int i, xProcessStdio mode, int *parent,
                       int *child) {
  // A daemon may have closed a standard descriptor. Give the child a
  // usable stream, just as the Windows backend does for missing handles.
  if (mode == xProcessStdio_Inherit && fcntl(i, F_GETFD) < 0 && errno == EBADF)
    mode = xProcessStdio_Null;
  if (mode == xProcessStdio_Null)
    return posix_spawn_file_actions_addopen(actions, i, "/dev/null", i ? O_WRONLY : O_RDONLY, 0);
  if (mode == xProcessStdio_Inherit) {
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    return posix_spawn_file_actions_addinherit_np(actions, i);
#else
    return posix_spawn_file_actions_adddup2(actions, i, i);
#endif
  }
  if (mode != xProcessStdio_Piped) return EINVAL;

  int ends[2];
  int error = create_pipe(ends);
  if (error) return error;
  *parent = ends[i == 0];
  *child  = ends[i != 0];
  if (fcntl(*parent, F_SETFL, O_NONBLOCK) < 0) return errno;
#ifdef F_SETNOSIGPIPE
  if (i == 0 && fcntl(*parent, F_SETNOSIGPIPE, 1) < 0) return errno;
#endif
  return posix_spawn_file_actions_adddup2(actions, *child, i);
}

static int configure_child(posix_spawnattr_t *attr, posix_spawn_file_actions_t *actions,
                           const xProcessConf *conf) {
  short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
  flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#elif defined(X_HAS_SPAWN_CLOSEFROM_NP)
  int close_error = posix_spawn_file_actions_addclosefrom_np(actions, 3);
  if (close_error) return close_error;
#endif
  sigset_t empty, defaults;
  sigemptyset(&empty);
  sigemptyset(&defaults);
  sigaddset(&defaults, SIGPIPE);
  sigaddset(&defaults, SIGTERM);
  int rc = posix_spawnattr_setflags(attr, flags);
  if (!rc) rc = posix_spawnattr_setpgroup(attr, 0);
  if (!rc) rc = posix_spawnattr_setsigmask(attr, &empty);
  if (!rc) rc = posix_spawnattr_setsigdefault(attr, &defaults);
  if (rc || !conf->cwd) return rc;
#if defined(X_HAS_SPAWN_CHDIR) || \
  (defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 260000)
  return posix_spawn_file_actions_addchdir(actions, conf->cwd);
#elif defined(X_HAS_SPAWN_CHDIR_NP) || \
  (defined(__APPLE__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 101500)
  return posix_spawn_file_actions_addchdir_np(actions, conf->cwd);
#else
  return ENOTSUP;
#endif
}

static int spawn_child(struct xProcess_ *p, const xProcessConf *conf, char **argv) {
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t          attr;
  int                        error = posix_spawn_file_actions_init(&actions);
  if (error) return error;
  error = posix_spawnattr_init(&attr);
  if (error) {
    posix_spawn_file_actions_destroy(&actions);
    return error;
  }
  const xProcessStdio modes[3] = {conf->in, conf->out, conf->err};
  int                 child[3] = {-1, -1, -1};
  for (int i = 0; i < 3 && !error; ++i)
    error = setup_stdio(&actions, i, modes[i], &p->fd[i], &child[i]);
  if (!error) error = configure_child(&attr, &actions, conf);
  if (!error) {
#ifdef __APPLE__
    char **env = *_NSGetEnviron();
#else
    char **env = environ;
#endif
    const char **merged = NULL;
    if (conf->env) error = xProcessEnvironment(conf, (const char *const *)env, &merged);
    if (!error)
      error = posix_spawnp(&p->watch.pid, conf->program, &actions, &attr, argv,
                           merged ? (char *const *)merged : env);
    free(merged);
  }
  for (int i = 0; i < 3; ++i)
    if (child[i] >= 0) close(child[i]);
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&actions);
  return error;
}

xErrno xProcessSpawn(const xProcessConf *conf, xProcessReadyFunc on_ready, xProcessExitFunc on_exit,
                     void *ud, xProcess *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!conf || !conf->program || !*conf->program || !on_exit || !on_ready) return xErrno_InvalidArg;
  if (!xEventLoopCurrent()) return xErrno_InvalidState;

  size_t argc = 1;
  if (conf->args)
    while (conf->args[argc - 1])
      ++argc;
  char **argv = calloc(argc + 1, sizeof(*argv));
  if (!argv) return xErrno_NoMemory;
  argv[0] = (char *)conf->program;
  for (size_t i = 1; i < argc; ++i)
    argv[i] = (char *)conf->args[i - 1];

  struct xProcess_ *p = calloc(1, sizeof(*p));
  if (!p) {
    free(argv);
    return xErrno_NoMemory;
  }
  p->ready = on_ready;
  p->exit  = on_exit;
  p->arg   = ud;
  p->fd[0] = p->fd[1] = p->fd[2] = -1;
  int error                      = spawn_child(p, conf, argv);
  free(argv);
  if (error) {
    p->exited = 1;
    xProcessDestroy(p);
    errno = error;
    return xErrno_SysError;
  }
  xErrno rc = xChildWatchStart(&p->watch, p->watch.pid, on_exit_status, p);
  if (rc != xErrno_Ok) {
    xProcessDestroy(p);
    return rc;
  }
  *out = p;
  return xErrno_Ok;
}

int xProcessPid(xProcess process) {
  struct xProcess_ *p = process;
  return p ? (int)p->watch.pid : -1;
}

xErrno xProcessTerminate(xProcess process, int force) {
  struct xProcess_ *p = process;
  if (!p || p->exited) return xErrno_InvalidState;
  int sig = force ? SIGKILL : SIGTERM;
  if (kill(-p->watch.pid, sig) == 0) return xErrno_Ok;
  if (errno == ESRCH && kill(p->watch.pid, sig) == 0) return xErrno_Ok;
  return xErrno_SysError;
}

void xProcessDestroy(xProcess process) {
  struct xProcess_ *p = process;
  if (!p) return;
  xChildWatchStop(&p->watch);
  for (int i = 0; i < 3; ++i)
    xProcessClosePipe(p, i);
  if (!p->exited) {
    xProcessTerminate(p, 1);
    while (waitpid(p->watch.pid, NULL, 0) < 0 && errno == EINTR)
      ;
  }
  free(p);
}

#endif // !_WIN32
