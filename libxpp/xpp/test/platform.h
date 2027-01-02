/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_PLATFORM_H
#define XPP_TEST_PLATFORM_H

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cwchar>
#include <regex>
#else
#include <dirent.h>
#include <fcntl.h>
#include <regex.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char **environ;
#endif
#endif

#include <xpp/compiler.h>
#include <xpp/path.h>
#include <xpp/result.h>

namespace xpp {
namespace _ {
namespace testing {

struct ChildResult {
  int         code      = -1;
  int         signal    = 0;
  bool        truncated = false;
  std::string output;

  void append(const char *data, size_t size) {
    // Keep draining the pipe after the diagnostic limit so a verbose child
    // cannot block waiting for the parent to read its last write.
    const size_t limit = 1024 * 1024;
    if (size > limit - output.size()) truncated = true;
    output.append(data, (std::min)(size, limit - output.size()));
  }
};

#ifdef _WIN32

inline Result<PathBuf, int> temp_root() {
  wchar_t root[MAX_PATH + 1];
  DWORD   size = GetTempPathW(MAX_PATH + 1, root);
  if (!size) return err(static_cast<int>(GetLastError()));
  if (size > MAX_PATH) return err(static_cast<int>(ERROR_FILENAME_EXCED_RANGE));
  return ok(PathBuf(root, size));
}

inline Result<PathBuf, int> child_directory(const char *leaf) {
  auto root = temp_root();
  if (!root) return err(root.unwrap_err());
  // Only the generated ASCII leaf travels through the child's narrow argv.
  std::wstring name(leaf, leaf + std::strlen(leaf));
  return ok(root->join(name.c_str()));
}

inline Result<PathBuf, int> create_directory() {
  auto root = temp_root();
  if (!root) return err(root.unwrap_err());
  const auto text   = root->as_path().as_native();
  const auto prefix = std::wstring(text.data(), text.size()) + L"xpp-" +
                      std::to_wstring(GetCurrentProcessId()) + L"-";
  static std::atomic<unsigned> serial{0};
  for (unsigned i = 0; i < 1024; ++i) {
    const auto path = prefix + std::to_wstring(++serial);
    if (CreateDirectoryW(path.c_str(), nullptr)) return ok(PathBuf(path.c_str()));
    if (GetLastError() != ERROR_ALREADY_EXISTS) break;
  }
  return err(static_cast<int>(GetLastError()));
}

inline bool remove_tree(const std::wstring &path) {
  DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND;
  if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path.c_str()) != 0;
  if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    WIN32_FIND_DATAW data{};
    HANDLE           search = FindFirstFileW((path + L"\\*").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
      if (std::wcscmp(data.cFileName, L".") && std::wcscmp(data.cFileName, L".."))
        ok = remove_tree(path + L"\\" + data.cFileName) && ok;
    } while (FindNextFileW(search, &data));
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(search);
    if (!ok) return false;
  }
  return RemoveDirectoryW(path.c_str()) != 0;
}

inline bool remove_directory(const PathBuf &path) {
  const auto text = path.as_path().as_native();
  return remove_tree(std::wstring(text.data(), text.size()));
}

inline bool matches(const std::string &output, const char *pattern) {
#if XPP_HAS_EXCEPTIONS
  try {
#endif
    return std::regex_search(output, std::regex(pattern));
#if XPP_HAS_EXCEPTIONS
  } catch (const std::regex_error &) {
    return false;
  }
#endif
}

inline bool spawn_child(const char *, const std::string &label, unsigned index, Path directory,
                        ChildResult &result) {
  wchar_t exe[32768];
  DWORD   count = GetModuleFileNameW(nullptr, exe, 32768);
  if (!count || count >= 32768) return false;
  const auto   leaf    = directory.file_name().unwrap().as_native();
  std::wstring command = L"\"" + std::wstring(exe, count) + L"\" --filter=" +
                         std::wstring(label.begin(), label.end()) + L" --child=" +
                         std::to_wstring(index) + L" " + std::wstring(leaf.data(), leaf.size());
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE              input = nullptr, output = nullptr;
  if (!CreatePipe(&input, &output, &security, 0)) return false;
  STARTUPINFOW startup{};
  startup.cb         = sizeof(startup);
  startup.dwFlags    = STARTF_USESTDHANDLES;
  startup.hStdError  = output;
  startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  startup.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION process{};
  bool                started = SetHandleInformation(input, HANDLE_FLAG_INHERIT, 0) &&
                 CreateProcessW(exe, &command[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                &startup, &process);
  CloseHandle(output);
  if (!started) {
    CloseHandle(input);
    return false;
  }
  CloseHandle(process.hThread);
  char  buf[4096];
  DWORD size;
  while (ReadFile(input, buf, sizeof(buf), &size, nullptr) && size)
    result.append(buf, size);
  CloseHandle(input);
  DWORD status = 0;
  bool  ok     = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(process.hProcess, &status);
  CloseHandle(process.hProcess);
  result.code = static_cast<int>(status);
  return ok;
}

#else

inline Result<PathBuf, int> child_directory(const char *path) {
  return ok(PathBuf(path));
}

inline Result<PathBuf, int> create_directory() {
  const char *root     = std::getenv("TMPDIR");
  auto       *absolute = realpath(root && *root ? root : "/tmp", nullptr);
  if (!absolute) return err(errno);
  std::string path(absolute);
  std::free(absolute);
  path += "/xpp-test-XXXXXX";
  if (!mkdtemp(&path[0])) return err(errno);
  return ok(PathBuf(path.c_str()));
}

// Open directories relative to their parent. A symlink inside the scratch
// directory is removed as a leaf, even when it points at another directory.
inline bool remove_tree(int parent, const char *name) {
  int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return true;
    if (errno == ENOTDIR || errno == ELOOP) return unlinkat(parent, name, 0) == 0;
    return false;
  }
  DIR *dir = fdopendir(fd);
  if (!dir) {
    close(fd);
    return false;
  }
  bool ok = true;
  for (;;) {
    errno       = 0;
    auto *entry = readdir(dir);
    if (!entry) {
      if (errno) ok = false;
      break;
    }
    if (std::strcmp(entry->d_name, ".") && std::strcmp(entry->d_name, ".."))
      ok = remove_tree(fd, entry->d_name) && ok;
  }
  closedir(dir);
  return ok && unlinkat(parent, name, AT_REMOVEDIR) == 0;
}

inline bool remove_directory(const PathBuf &path) {
  auto text = path.to_c_string();
  return text && remove_tree(AT_FDCWD, text.unwrap().c_str());
}

inline bool matches(const std::string &output, const char *pattern) {
  regex_t regex;
  if (regcomp(&regex, pattern, REG_EXTENDED | REG_NOSUB)) return false;
  bool match = regexec(&regex, output.c_str(), 0, nullptr, 0) == 0;
  regfree(&regex);
  return match;
}

inline bool spawn_child(const char *exe, const std::string &label, unsigned index, Path directory,
                        ChildResult &result) {
  std::string filter = "--filter=" + label;
  std::string child  = "--child=" + std::to_string(index);
  const auto  native = directory.as_native();
  std::string path(native.data(), native.size());
  char       *args[] = {const_cast<char *>(exe), &filter[0], &child[0], &path[0], nullptr};
#if defined(__APPLE__)
  auto env = *_NSGetEnviron();
#else
  auto env = environ;
#endif
  int pipe_fd[2];
  if (pipe(pipe_fd)) return false;
  pid_t                      pid = 0;
  posix_spawn_file_actions_t actions;
  int                        error = posix_spawn_file_actions_init(&actions);
  if (!error) {
    error = posix_spawn_file_actions_addclose(&actions, pipe_fd[0]);
    if (!error) error = posix_spawn_file_actions_adddup2(&actions, pipe_fd[1], STDERR_FILENO);
    if (!error && pipe_fd[1] != STDERR_FILENO)
      error = posix_spawn_file_actions_addclose(&actions, pipe_fd[1]);
    if (!error) error = posix_spawnp(&pid, exe, &actions, nullptr, args, env);
    posix_spawn_file_actions_destroy(&actions);
  }
  close(pipe_fd[1]);
  if (error) {
    close(pipe_fd[0]);
    return false;
  }

  char    buf[4096];
  ssize_t size;
  for (;;) {
    size = read(pipe_fd[0], buf, sizeof(buf));
    if (size < 0 && errno == EINTR) continue;
    if (size <= 0) break;
    result.append(buf, static_cast<size_t>(size));
  }
  close(pipe_fd[0]);
  int   status = 0;
  pid_t done;
  do {
    done = waitpid(pid, &status, 0);
  } while (done < 0 && errno == EINTR);
  if (size < 0 || done != pid) return false;
  if (WIFEXITED(status)) result.code = WEXITSTATUS(status);
  if (WIFSIGNALED(status)) result.signal = WTERMSIG(status);
  return true;
}

#endif

} // namespace testing
} // namespace _
} // namespace xpp

#endif // XPP_TEST_PLATFORM_H
