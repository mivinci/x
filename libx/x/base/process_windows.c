/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef _WIN32

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <x/base/event.h>
#include <x/base/process_private.h>

struct xProcess_ {
  HANDLE            handle;
  HANDLE            job;
  DWORD             pid;
  HANDLE            pipes[3];
  DWORD             remaining[3];
  int               read_error[3];
  int               waiting[3];
  int               next_pipe;
  int               exited;
  xTimer            timer;
  xProcessReadyFunc ready;
  xProcessExitFunc  exit;
  void             *arg;
};

static int xprocess_map_errno(DWORD error) {
  switch (error) {
  case ERROR_FILE_NOT_FOUND:
  case ERROR_PATH_NOT_FOUND:
  case ERROR_INVALID_DRIVE:
  case ERROR_INVALID_NAME:
    return ENOENT;
  case ERROR_ACCESS_DENIED:
  case ERROR_SHARING_VIOLATION:
    return EACCES;
  case ERROR_NOT_ENOUGH_MEMORY:
  case ERROR_OUTOFMEMORY:
    return ENOMEM;
  case ERROR_BAD_EXE_FORMAT:
    return ENOEXEC;
  case ERROR_INVALID_HANDLE:
    return EBADF;
  case ERROR_INVALID_PARAMETER:
    return EINVAL;
  case ERROR_TOO_MANY_OPEN_FILES:
    return EMFILE;
  case ERROR_NO_DATA:
  case ERROR_BROKEN_PIPE:
  case ERROR_PIPE_NOT_CONNECTED:
    return EPIPE;
  case ERROR_NOT_SUPPORTED:
    return ENOSYS;
  default:
    return EIO;
  }
}

static int xprocess_char(wchar_t **cursor, size_t *remaining, wchar_t value) {
  if (!*remaining) return -1;
  *(*cursor)++ = value;
  --*remaining;
  return 0;
}

/* Microsoft CRT quoting: double backslashes before quotes, not generally. */
static int xprocess_argument(wchar_t **cursor, size_t *remaining, const wchar_t *arg,
                             int force_quote) {
  size_t length = wcslen(arg);
  int    quote  = force_quote || !length;
  for (size_t i = 0; i < length && !quote; ++i)
    if (arg[i] == L'"' || iswspace(arg[i])) quote = 1;
  if (!quote) {
    for (size_t i = 0; i < length; ++i)
      if (xprocess_char(cursor, remaining, arg[i])) return -1;
    return 0;
  }
  if (xprocess_char(cursor, remaining, L'"')) return -1;
  size_t slashes = 0;
  for (size_t i = 0;; ++i) {
    wchar_t value = arg[i];
    if (value == L'\\') {
      ++slashes;
      continue;
    }
    if (value == L'"')
      slashes = slashes * 2 + 1;
    else if (!value)
      slashes *= 2;
    if (slashes >= *remaining) return -1;
    for (size_t j = 0; j < slashes; ++j)
      if (xprocess_char(cursor, remaining, L'\\')) return -1;
    slashes = 0;
    if (!value) break;
    if (xprocess_char(cursor, remaining, value)) return -1;
  }
  return xprocess_char(cursor, remaining, L'"');
}

static wchar_t *xprocess_command_line(const xProcessConf *conf) {
  size_t capacity = wcslen(conf->program) + 3;
  if (wcschr(conf->program, L'"') || capacity > 32767) goto invalid;
  if (conf->args) {
    for (size_t i = 0; conf->args[i]; ++i) {
      size_t len = wcslen(conf->args[i]);
      if (len > 32767) goto invalid;
      capacity += len * 2 + 3;
      if (capacity >= 32767) {
        capacity = 32767;
        break;
      }
    }
  }
  wchar_t *line = (wchar_t *)malloc(capacity * sizeof(*line));
  if (!line) {
    errno = ENOMEM;
    return NULL;
  }
  wchar_t *cursor    = line;
  size_t   remaining = capacity;
  if (xprocess_argument(&cursor, &remaining, conf->program, 1)) goto fail;
  if (conf->args) {
    for (size_t i = 0; conf->args[i]; ++i) {
      if (xprocess_char(&cursor, &remaining, L' ') ||
          xprocess_argument(&cursor, &remaining, conf->args[i], 0))
        goto fail;
    }
  }
  if (xprocess_char(&cursor, &remaining, L'\0')) goto fail;
  return line;
fail:
  free(line);
invalid:
  errno = EINVAL;
  return NULL;
}

static int compare_environment(const void *a, const void *b) {
  const wchar_t *left  = *(const wchar_t *const *)a;
  const wchar_t *right = *(const wchar_t *const *)b;
  return CompareStringOrdinal(left, -1, right, -1, TRUE) - CSTR_EQUAL;
}

static int environment_block(const xProcessConf *conf, wchar_t **out) {
  if (!conf->env) return 0;
  wchar_t        *raw    = NULL;
  const wchar_t **parent = NULL;
  if (conf->extend_env) {
    raw = GetEnvironmentStringsW();
    if (!raw) return xprocess_map_errno(GetLastError());
    size_t count = 0;
    for (wchar_t *s = raw; *s; s += wcslen(s) + 1)
      ++count;
    parent = calloc(count + 1, sizeof(*parent));
    if (!parent) {
      FreeEnvironmentStringsW(raw);
      return ENOMEM;
    }
    size_t index = 0;
    for (wchar_t *s = raw; *s; s += wcslen(s) + 1)
      parent[index++] = s;
  }

  const wchar_t **items = NULL;
  int             error = xProcessEnvironment(conf, parent, &items);
  if (error) goto done;
  size_t total = 2;
  size_t count = 0;
  while (items[count]) {
    size_t length = wcslen(items[count++]) + 1;
    if (length > SIZE_MAX - total) {
      error = ENOMEM;
      goto done;
    }
    total += length;
  }
  qsort(items, count, sizeof(*items), compare_environment);
  wchar_t *block = calloc(total, sizeof(*block));
  if (!block) {
    error = ENOMEM;
    goto done;
  }
  *out = block;
  for (size_t i = 0; i < count; ++i) {
    size_t length = wcslen(items[i]) + 1;
    memcpy(block, items[i], length * sizeof(*block));
    block += length;
  }
done:
  free(items);
  free(parent);
  if (raw) FreeEnvironmentStringsW(raw);
  return error;
}

static void close_handle(HANDLE *handle) {
  if (*handle && *handle != INVALID_HANDLE_VALUE) CloseHandle(*handle);
  *handle = NULL;
}

static int setup_pipe(struct xProcess_ *p, int i, xProcessStdio mode, HANDLE *child) {
  SECURITY_ATTRIBUTES attr = {sizeof(attr), NULL, TRUE};
  if (mode == xProcessStdio_Inherit) {
    const DWORD ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    HANDLE      old   = GetStdHandle(ids[i]);
    if (old && old != INVALID_HANDLE_VALUE) {
      HANDLE self = GetCurrentProcess();
      if (!DuplicateHandle(self, old, self, child, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return xprocess_map_errno(GetLastError());
      return 0;
    }
    mode = xProcessStdio_Null;
  }

  DWORD access = i ? GENERIC_WRITE : GENERIC_READ;
  if (mode == xProcessStdio_Null) {
    *child = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &attr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  } else if (mode == xProcessStdio_Piped) {
    // Only the parent is nonblocking. The client end remains a normal
    // synchronous byte stream for programs using the CRT or ReadFile.
    static LONG serial;
    wchar_t     name[96];
    swprintf(name, 96, L"\\\\.\\pipe\\xpp-%lu-%lu", (unsigned long)GetCurrentProcessId(),
             (unsigned long)InterlockedIncrement(&serial));
    DWORD direction = i ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND;
    p->pipes[i]     = CreateNamedPipeW(name, direction | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT |
                                         PIPE_REJECT_REMOTE_CLIENTS,
                                       1, 65536, 65536, 0, NULL);
    if (p->pipes[i] == INVALID_HANDLE_VALUE) return xprocess_map_errno(GetLastError());
    *child = CreateFileW(name, access, 0, &attr, OPEN_EXISTING, 0, NULL);
  } else {
    return EINVAL;
  }
  return *child == INVALID_HANDLE_VALUE ? xprocess_map_errno(GetLastError()) : 0;
}

// WSAPoll only accepts sockets. Check handles on the owning loop, without
// a reader thread per pipe. Return immediately after either user callback:
// that callback can destroy the process and cancel the repeating timer.
static void check_process(void *arg) {
  struct xProcess_ *p    = arg;
  DWORD             wait = WaitForSingleObject(p->handle, 0);
  if (wait != WAIT_TIMEOUT) {
    xProcessStatus result = {0};
    DWORD          code;
    if (wait == WAIT_OBJECT_0 && GetExitCodeProcess(p->handle, &code))
      result.code = (int)code;
    else
      result.error = xprocess_map_errno(GetLastError());
    p->exited = 1;
    xTimerStop(p->timer);
    p->timer = NULL;
    xProcessClosePipe(p, xProcessPipe_Stdin);
    for (int i = 1; i <= 2; ++i) {
      if (!p->pipes[i] || PeekNamedPipe(p->pipes[i], NULL, 0, NULL, &p->remaining[i], NULL))
        continue;
      DWORD error = GetLastError();
      if (error != ERROR_BROKEN_PIPE && error != ERROR_PIPE_NOT_CONNECTED)
        p->read_error[i] = xprocess_map_errno(error);
    }
    p->exit(p, &result, p->arg);
    return;
  }
  // A callback can immediately rearm its pipe. Give all three streams a turn.
  for (int n = 0; n < 3; ++n) {
    int i = (p->next_pipe + n) % 3;
    if (!p->waiting[i]) continue;
    DWORD available = 0;
    if (i && PeekNamedPipe(p->pipes[i], NULL, 0, NULL, &available, NULL) && !available) continue;
    p->waiting[i] = 0;
    p->next_pipe  = (i + 1) % 3;
    p->ready(p, (xProcessPipe)i, p->arg);
    return;
  }
}

static int launch(struct xProcess_ *p, const xProcessConf *conf) {
  wchar_t *line = xprocess_command_line(conf);
  if (!line) return errno;
  wchar_t            *environment      = NULL;
  HANDLE              handles[3]       = {NULL, NULL, NULL};
  STARTUPINFOEXW      startup          = {0};
  PROCESS_INFORMATION info             = {0};
  int                 attributes_ready = 0;
  int                 error            = environment_block(conf, &environment);
  if (error) goto done;
  const xProcessStdio modes[] = {conf->in, conf->out, conf->err};
  for (int i = 0; i < 3; ++i) {
    error = setup_pipe(p, i, modes[i], &handles[i]);
    if (error) goto done;
  }

  // Restrict inheritance even if other workers are launching concurrently.
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &size);
  startup.lpAttributeList = malloc(size);
  if (!startup.lpAttributeList) {
    error = ENOMEM;
    goto done;
  }
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) goto fail;
  attributes_ready = 1;
  if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                 handles, sizeof(handles), NULL, NULL))
    goto fail;
  startup.StartupInfo.cb         = sizeof(startup);
  startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput  = handles[0];
  startup.StartupInfo.hStdOutput = handles[1];
  startup.StartupInfo.hStdError  = handles[2];

  p->job = CreateJobObjectW(NULL, NULL);
  if (!p->job) goto fail;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
  limits.BasicLimitInformation.LimitFlags     = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    goto fail;
  DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP |
                EXTENDED_STARTUPINFO_PRESENT;
  if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, flags, environment, conf->cwd,
                      &startup.StartupInfo, &info))
    goto fail;
  p->pid    = info.dwProcessId;
  p->handle = info.hProcess;
  if (!AssignProcessToJobObject(p->job, p->handle) || ResumeThread(info.hThread) == (DWORD)-1) {
    error = xprocess_map_errno(GetLastError());
    TerminateProcess(p->handle, 1);
    WaitForSingleObject(p->handle, INFINITE);
    p->exited = 1;
  }
  close_handle(&info.hThread);
  goto done;
fail:
  error = xprocess_map_errno(GetLastError());
done:
  if (attributes_ready) DeleteProcThreadAttributeList(startup.lpAttributeList);
  free(startup.lpAttributeList);
  for (int i = 0; i < 3; ++i)
    close_handle(&handles[i]);
  free(line);
  free(environment);
  return error;
}

xErrno xProcessSpawn(const xProcessConf *conf, xProcessReadyFunc on_ready, xProcessExitFunc on_exit,
                     void *ud, xProcess *out) {
  if (!out) return xErrno_InvalidArg;
  *out = NULL;
  if (!conf || !conf->program || !*conf->program || !on_ready || !on_exit) return xErrno_InvalidArg;
  if (!xEventLoopCurrent()) return xErrno_InvalidState;
  struct xProcess_ *p = calloc(1, sizeof(*p));
  if (!p) return xErrno_NoMemory;
  p->ready  = on_ready;
  p->exit   = on_exit;
  p->arg    = ud;
  int error = launch(p, conf);
  if (error) {
    xProcessDestroy(p);
    errno = error;
    return xErrno_SysError;
  }
  p->timer = xTimerStart(check_process, p, NULL, 0, 2);
  if (!p->timer) {
    xProcessDestroy(p);
    return xErrno_NoMemory;
  }
  *out = p;
  return xErrno_Ok;
}

int xProcessPid(xProcess process) {
  struct xProcess_ *p = process;
  return p ? (int)p->pid : -1;
}

xErrno xProcessRead(xProcess process, xProcessPipe pipe, void *data, size_t size, size_t *count) {
  struct xProcess_ *p = process;
  if (!p || !count || (!data && size) || pipe < 1 || pipe > 2) return xErrno_InvalidArg;
  *count        = 0;
  HANDLE handle = p->pipes[pipe];
  if (!handle) return xErrno_InvalidState;
  if (p->read_error[pipe]) {
    errno = p->read_error[pipe];
    return xErrno_SysError;
  }
  if (p->exited && size > p->remaining[pipe]) size = p->remaining[pipe];
  if (!size) return xErrno_Ok;
  DWORD n;
  if (ReadFile(handle, data, (DWORD)(size > MAXDWORD ? MAXDWORD : size), &n, NULL)) {
    *count = n;
    if (p->exited) p->remaining[pipe] -= n;
    return xErrno_Ok;
  }
  DWORD error = GetLastError();
  if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) return xErrno_Ok;
  if (error == ERROR_NO_DATA) {
    if (p->exited) return xErrno_Ok;
    p->waiting[pipe] = 1;
    return xErrno_Again;
  }
  errno = xprocess_map_errno(error);
  return xErrno_SysError;
}

xErrno xProcessWrite(xProcess process, const void *data, size_t size, size_t *count) {
  struct xProcess_ *p = process;
  if (!p || !count || (!data && size)) return xErrno_InvalidArg;
  *count = 0;
  if (!p->pipes[0]) return xErrno_InvalidState;
  if (!size) return xErrno_Ok;
  DWORD n;
  if (!WriteFile(p->pipes[0], data, (DWORD)(size > MAXDWORD ? MAXDWORD : size), &n, NULL)) {
    errno = xprocess_map_errno(GetLastError());
    return xErrno_SysError;
  }
  if (!n) {
    p->waiting[0] = 1;
    return xErrno_Again;
  }
  *count = n;
  return xErrno_Ok;
}

void xProcessClosePipe(xProcess process, xProcessPipe pipe) {
  struct xProcess_ *p = process;
  if (!p || pipe < 0 || pipe > 2) return;
  p->waiting[pipe] = 0;
  close_handle(&p->pipes[pipe]);
}

xErrno xProcessTerminate(xProcess process, int force) {
  struct xProcess_ *p = process;
  if (!p || p->exited) return xErrno_InvalidState;
  if (!force && GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, p->pid)) return xErrno_Ok;
  if (TerminateJobObject(p->job, 1) || TerminateProcess(p->handle, 1)) return xErrno_Ok;
  errno = xprocess_map_errno(GetLastError());
  return xErrno_SysError;
}

void xProcessDestroy(xProcess process) {
  struct xProcess_ *p = process;
  if (!p) return;
  if (p->timer) xTimerStop(p->timer);
  for (int i = 0; i < 3; ++i)
    close_handle(&p->pipes[i]);
  if (p->handle && !p->exited) {
    xProcessTerminate(p, 1);
    WaitForSingleObject(p->handle, INFINITE);
  }
  close_handle(&p->handle);
  close_handle(&p->job);
  free(p);
}

#endif // _WIN32
