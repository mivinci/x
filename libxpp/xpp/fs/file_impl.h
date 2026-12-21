/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_impl.h - Inline definitions included by file.h.
 */

#ifndef XPP_FS_FILE_IMPL_H
#define XPP_FS_FILE_IMPL_H

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <utility>

#include <xpp/fs/file_adapter.h>

namespace xpp {
namespace fs {
namespace _ {

template <class T> Promise<io::Result<T>> failure(io::Error error) {
  return xpp::resolve(io::Result<T>(err, error));
}

inline xFsReq descriptor_request(xFsOp op, int fd) {
  xFsReq req{};
  req.op   = op;
  req.file = xFsFileFromFd(fd);
  return req;
}

inline Promise<io::Result<size_t>> transfer(xFsOp op, int fd, void *buf, size_t len, off_t offset) {
  if (fd < 0) return failure<size_t>(io::Error::from_errno(EBADF));
  if ((!buf && len) || offset < 0) return failure<size_t>(io::Error(io::ErrorKind::InvalidInput));
  auto req   = descriptor_request(op, fd);
  req.buf    = buf;
  req.len    = len;
  req.offset = offset;
  return submit<size_t>(
    req, [](const xFsReq &r) { return io::Result<size_t>(ok, static_cast<size_t>(r.retval)); });
}

// A running work() callable may outlive both the promise and the public
// handle. Keep a private descriptor in the callable, including on cancellation.
template <class F> struct FileWork {
  File file;
  F    fn;

  auto operator()() -> decltype(fn(file.raw_fd())) {
    return fn(file.raw_fd());
  }
};

template <class T, class F> Promise<io::Result<T>> submit_work(File file, F fn) {
  using Result  = io::Result<T>;
  using Adapter = xpp::_::WorkAdapter<Result, FileWork<F>>;
  // xWorkSubmit reports a null handle for both a full queue and allocation
  // failure. It supplies no more specific error in a bound loop.
  return xpp::adapt<Result, Adapter>(
    FileWork<F>{std::move(file), std::move(fn)}, [](PromiseResolver<Result> &resolver) {
      auto code = xEventLoopCurrent() ? xErrno_Unknown : xErrno_InvalidContext;
      resolver.resolve(Result(err, io::Error::from_xerrno(code)));
    });
}

template <class T, class F> Promise<io::Result<T>> with_file(int fd, F fn) {
  if (fd < 0) return failure<T>(io::Error::from_errno(EBADF));
  if (!xEventLoopCurrent()) return failure<T>(io::Error::from_xerrno(xErrno_InvalidContext));
  int copy;
  do {
    copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 1);
  } while (copy < 0 && errno == EINTR);
  if (copy < 0) return failure<T>(io::Error::from_errno(errno));
  return submit_work<T>(File::from_raw_fd(copy), std::move(fn));
}

inline io::Result<Vec<uint8_t>> read_bytes(int fd) {
  struct ::stat st;
  if (::fstat(fd, &st) != 0) return err(io::Error::from_errno(errno));
  if (S_ISDIR(st.st_mode)) return err(io::Error::from_errno(EISDIR));
  if (st.st_size < 0 || static_cast<uintmax_t>(st.st_size) > SIZE_MAX)
    return err(io::Error::from_errno(EOVERFLOW));
  if (st.st_size == 0) {
    // A zero-size snapshot skips pread, but fstat also succeeds on write-only files.
    int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) return err(io::Error::from_errno(errno));
    if ((flags & O_ACCMODE) == O_WRONLY) return err(io::Error::from_errno(EBADF));
  }
  Vec<uint8_t> buf;
  if (buf.try_resize(static_cast<size_t>(st.st_size), 0).is_err())
    return err(io::Error::from_xerrno(xErrno_NoMemory));
  size_t total = 0;
  while (total < buf.len()) {
    auto n = ::pread(fd, buf.data() + total, buf.len() - total, static_cast<off_t>(total));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) return err(io::Error::from_errno(errno));
    if (!n) break; // A concurrent truncate can put EOF before the original size.
    total += static_cast<size_t>(n);
  }
  buf.truncate(total);
  return ok(std::move(buf));
}

struct WriteBytes {
  Vec<uint8_t> data;

  io::Result<void> operator()(int fd) const {
    size_t total = 0;
    while (total < data.len()) {
      auto n = ::pwrite(fd, data.data() + total, data.len() - total, static_cast<off_t>(total));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) return err(io::Error::from_errno(errno));
      if (!n) return err(io::Error(io::ErrorKind::WriteZero));
      total += static_cast<size_t>(n);
    }
    return ok;
  }
};

inline io::Result<WriteBytes> copy_bytes(const void *buf, size_t len) {
  if (!buf && len) return err(io::Error(io::ErrorKind::InvalidInput));
  WriteBytes bytes;
  if (bytes.data.try_resize(len, 0).is_err()) return err(io::Error::from_xerrno(xErrno_NoMemory));
  if (len) std::memcpy(bytes.data.data(), buf, len);
  return ok(std::move(bytes));
}

struct WriteFile {
  WriteBytes                bytes;
  Promise<io::Result<void>> operator()(File file) {
    return submit_work<void>(std::move(file), std::move(bytes));
  }
};

inline Promise<io::Result<void>> path_operation(xFsOp op, const char *path, int mode = 0,
                                                const char *new_path = nullptr) {
  if (!path || (op == xFsOpRename && !new_path))
    return failure<void>(io::Error(io::ErrorKind::InvalidInput));
  xFsReq req{};
  req.op   = op;
  req.path = path;
  req.mode = mode;
  req.buf  = const_cast<char *>(new_path);
  return submit_void(req);
}

} // namespace _

inline void File::close_sync() {
  if (is_open()) ::close(m_fd);
  m_fd = -1;
}

inline Promise<io::Result<File>> File::open(const char *path) {
  return open(path, O_RDONLY, 0);
}

inline Promise<io::Result<File>> File::open(const char *path, int flags, int mode) {
  if (!path) return _::failure<File>(io::Error(io::ErrorKind::InvalidInput));
  xFsReq req{};
  req.op    = xFsOpOpen;
  req.path  = path;
  req.flags = flags;
  req.mode  = mode;
  return _::submit<File>(req, [](const xFsReq &r) {
    return io::Result<File>(ok, File::from_raw_fd(xFsFileFd(r.out_file)));
  });
}

inline Promise<io::Result<File>> File::create(const char *path, int mode) {
  return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

inline Promise<io::Result<size_t>> File::read(void *buf, size_t len) {
  return read(buf, len, m_cursor).map_ok([this](size_t n) {
    m_cursor += static_cast<off_t>(n);
    return n;
  });
}

inline Promise<io::Result<size_t>> File::write(const void *buf, size_t len) {
  return write(buf, len, m_cursor).map_ok([this](size_t n) {
    m_cursor += static_cast<off_t>(n);
    return n;
  });
}

inline Promise<io::Result<size_t>> File::read(void *buf, size_t len, off_t offset) {
  return _::transfer(xFsOpRead, m_fd, buf, len, offset);
}

inline Promise<io::Result<size_t>> File::write(const void *buf, size_t len, off_t offset) {
  return _::transfer(xFsOpWrite, m_fd, const_cast<void *>(buf), len, offset);
}

inline Promise<io::Result<void>> File::close() {
  if (!is_open()) return xpp::resolve(io::Result<void>(ok));
  auto pending = _::submit_void(_::descriptor_request(xFsOpClose, m_fd));
  m_fd         = -1;
  return pending;
}

inline Promise<io::Result<void>> File::sync_all() {
  return _::with_file<void>(m_fd, [](int fd) -> io::Result<void> {
    while (::fsync(fd) != 0) {
      if (errno != EINTR) return err(io::Error::from_errno(errno));
    }
    return ok;
  });
}

inline Promise<io::Result<Stat>> File::stat() {
  return _::with_file<Stat>(m_fd, [](int fd) -> io::Result<Stat> {
    struct ::stat st;
    if (::fstat(fd, &st) != 0) return err(io::Error::from_errno(errno));
    return ok(Stat{st.st_size, static_cast<int>(st.st_mode), static_cast<uint64_t>(st.st_mtime),
                   static_cast<uint64_t>(st.st_ctime)});
  });
}

inline Promise<io::Result<Vec<uint8_t>>> File::read_all() {
  return _::with_file<Vec<uint8_t>>(m_fd, _::read_bytes);
}

inline Promise<io::Result<String>> File::read_to_string() {
  return read_all().and_then([](Vec<uint8_t> data) {
    return String::from_utf8(std::move(data)).map_err([](Utf8Error) {
      return io::Error(io::ErrorKind::InvalidData);
    });
  });
}

inline Promise<io::Result<void>> File::write_all(const void *buf, size_t len) {
  auto bytes = _::copy_bytes(buf, len);
  if (!bytes) return _::failure<void>(bytes.unwrap_err());
  return _::with_file<void>(m_fd, std::move(bytes).unwrap());
}

inline Promise<io::Result<Stat>> stat(const char *path) {
  if (!path) return _::failure<Stat>(io::Error(io::ErrorKind::InvalidInput));
  xFsReq req{};
  req.op   = xFsOpStat;
  req.path = path;
  return _::submit<Stat>(req, [](const xFsReq &r) {
    const auto &s = r.stat;
    return io::Result<Stat>(ok, Stat{s.size, s.mode, s.mtime, s.ctime});
  });
}

inline Promise<io::Result<bool>> exists(const char *path) {
  return fs::stat(path).then([](io::Result<Stat> result) -> io::Result<bool> {
    if (result) return ok(true);
    const auto error = result.unwrap_err();
    if (error.kind() == io::ErrorKind::NotFound || error.kind() == io::ErrorKind::NotDirectory)
      return ok(false);
    return err(error);
  });
}

inline Promise<io::Result<Vec<uint8_t>>> read(const char *path) {
  return File::open(path).and_then([](File file) { return file.read_all(); });
}

inline Promise<io::Result<void>> write(const char *path, const void *buf, size_t len) {
  auto bytes = _::copy_bytes(buf, len);
  if (!bytes) return _::failure<void>(bytes.unwrap_err());
  return File::create(path).and_then(_::WriteFile{std::move(bytes).unwrap()});
}

inline Promise<io::Result<void>> create_dir(const char *path, int mode) {
  return _::path_operation(xFsOpMkdir, path, mode);
}

inline Promise<io::Result<void>> remove_file(const char *path) {
  return _::path_operation(xFsOpUnlink, path);
}

inline Promise<io::Result<void>> remove_dir(const char *path) {
  return _::path_operation(xFsOpRmdir, path);
}

inline Promise<io::Result<void>> rename(const char *old_path, const char *new_path) {
  return _::path_operation(xFsOpRename, old_path, 0, new_path);
}

} // namespace fs
} // namespace xpp

#endif // XPP_FS_FILE_IMPL_H
