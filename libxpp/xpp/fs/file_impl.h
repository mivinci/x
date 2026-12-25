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
#include <limits>
#include <utility>

#include <xpp/fs/file_adapter.h>

namespace xpp {
namespace fs {
namespace _ {

template <class T> Promise<io::Result<T>> failure(io::Error error) {
  return xpp::resolve(io::Result<T>(err, error));
}

inline bool fits_off_t(size_t value) noexcept {
  return static_cast<uintmax_t>(value) <=
         static_cast<uintmax_t>((std::numeric_limits<off_t>::max)());
}

inline io::Result<Stat> decode_stat(const xFsReq &r) {
  const auto &s = r.stat;
  return io::Result<Stat>(ok, Stat{s.size, s.mode, s.mtime, s.ctime});
}

inline io::Result<File> decode_file(const xFsReq &r) {
  return io::Result<File>(ok, File::from_raw_fd(xFsFileFd(r.out_file)));
}

inline xFsReq descriptor_request(xFsOp op, int fd) {
  xFsReq req{};
  req.op   = op;
  req.file = xFsFileFromFd(fd);
  return req;
}

inline Promise<io::Result<size_t>> transfer_impl(xFsOp op, int fd, void *buf, size_t len,
                                                 off_t offset, off_t *cursor) {
  if (fd < 0) return failure<size_t>(io::Error::from_errno(EBADF));
  if ((!buf && len) || offset < 0) return failure<size_t>(io::Error(io::ErrorKind::InvalidInput));
  if (cursor) {
    const auto max = static_cast<uintmax_t>((std::numeric_limits<off_t>::max)());
    if (static_cast<uintmax_t>(len) > max - static_cast<uintmax_t>(offset))
      return failure<size_t>(io::Error::from_errno(EOVERFLOW));
  }
  auto req     = descriptor_request(op, fd);
  req.buf      = buf;
  req.len      = len;
  req.offset   = offset;
  auto pending = submit<size_t>(
    req, [](const xFsReq &r) { return io::Result<size_t>(ok, static_cast<size_t>(r.retval)); });
  if (!cursor) return pending;
  return pending.map_ok([cursor](size_t n) {
    *cursor += static_cast<off_t>(n);
    return n;
  });
}

inline Promise<io::Result<size_t>> transfer(xFsOp op, int fd, void *buf, size_t len, off_t offset) {
  return transfer_impl(op, fd, buf, len, offset, nullptr);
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
#ifdef _WIN32
  int copy = ::_dup(fd);
  if (copy < 0) return failure<T>(io::Error::from_errno(errno));
#else
  int copy;
  do {
    copy = ::fcntl(fd, F_DUPFD_CLOEXEC, 1);
  } while (copy < 0 && errno == EINTR);
  if (copy < 0) return failure<T>(io::Error::from_errno(errno));
#endif
  return submit_work<T>(File::from_raw_fd(copy), std::move(fn));
}

inline Promise<io::Result<size_t>> cursor_advance(xFsOp op, int fd, void *buf, size_t len,
                                                  off_t &cursor) {
  return transfer_impl(op, fd, buf, len, cursor, &cursor);
}

#ifdef _WIN32
inline io::Result<size_t> stat_size(int fd) {
  struct ::_stat64 st;
  if (::_fstat64(fd, &st) != 0) return err(io::Error::from_errno(errno));
  if ((st.st_mode & _S_IFMT) == _S_IFDIR) return err(io::Error::from_errno(EISDIR));
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(SIZE_MAX) ||
      static_cast<uint64_t>(st.st_size) >
        static_cast<uint64_t>((std::numeric_limits<off_t>::max)()))
    return err(io::Error::from_errno(EOVERFLOW));
  return ok(static_cast<size_t>(st.st_size));
}
#else
inline io::Result<size_t> stat_size(int fd) {
  struct ::stat st;
  if (::fstat(fd, &st) != 0) return err(io::Error::from_errno(errno));
  if (S_ISDIR(st.st_mode)) return err(io::Error::from_errno(EISDIR));
  if (st.st_size < 0 || static_cast<uintmax_t>(st.st_size) > SIZE_MAX)
    return err(io::Error::from_errno(EOVERFLOW));
  return ok(static_cast<size_t>(st.st_size));
}
#endif
inline io::Result<size_t> transfer_all(int fd, void *buf, size_t size) {
  size_t total = 0;
  while (total < size) {
    if (!fits_off_t(total)) return err(io::Error::from_errno(EOVERFLOW));
    const size_t remaining = size - total;
    const size_t chunk     = remaining < (size_t{1} << 30) ? remaining : (size_t{1} << 30);
    xFsReq       req{};
    req.op     = xFsOpRead;
    req.file   = xFsFileFromFd(fd);
    req.buf    = static_cast<uint8_t *>(buf) + total;
    req.len    = chunk;
    req.offset = static_cast<off_t>(total);
    auto rc    = xFsReqSubmit(&req);
    if (rc != xErrno_Ok) return err(error_from_request(req));
    if (req.retval < 0) return err(error_from_request(req));
    if (!req.retval) break; // A concurrent truncate can put EOF before the original size.
    total += static_cast<size_t>(req.retval);
  }
  return ok(total);
}

inline io::Result<Vec<uint8_t>> read_bytes(int fd) {
  auto size_result = stat_size(fd);
  if (!size_result) return err(size_result.unwrap_err());
  const size_t size = size_result.unwrap();
  Vec<uint8_t> buf;
  if (buf.try_resize(size, 0).is_err()) return err(io::Error::from_xerrno(xErrno_NoMemory));
  if (size == 0) {
    // A zero-size snapshot skips pread, but fstat also succeeds on write-only files.
#ifdef _WIN32
    xFsReq req{};
    req.op   = xFsOpRead;
    req.file = xFsFileFromFd(fd);
    char probe;
    req.buf    = &probe;
    req.len    = 1;
    req.offset = 0;
    auto rc    = xFsReqSubmit(&req);
    if (rc != xErrno_Ok) return err(error_from_request(req));
    if (req.retval < 0) return err(error_from_request(req));
#else
    int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) return err(io::Error::from_errno(errno));
    if ((flags & O_ACCMODE) == O_WRONLY) return err(io::Error::from_errno(EBADF));
#endif
  }
  auto result = transfer_all(fd, buf.data(), size);
  if (!result) return err(result.unwrap_err());
  buf.truncate(result.unwrap());
  return ok(std::move(buf));
}
struct WriteBytes {
  Vec<uint8_t> data;

  io::Result<void> operator()(int fd) const {
    size_t total = 0;
    while (total < data.len()) {
      const size_t remaining = data.len() - total;
      const size_t chunk     = remaining < (size_t{1} << 30) ? remaining : (size_t{1} << 30);
      if (!fits_off_t(total)) return err(io::Error::from_errno(EOVERFLOW));
      xFsReq req{};
      req.op     = xFsOpWrite;
      req.file   = xFsFileFromFd(fd);
      req.buf    = const_cast<uint8_t *>(data.data() + total);
      req.len    = chunk;
      req.offset = static_cast<off_t>(total);
      auto rc    = xFsReqSubmit(&req);
      if (rc != xErrno_Ok) return err(error_from_request(req));
      if (req.retval < 0) return err(error_from_request(req));
      if (!req.retval) return err(io::Error(io::ErrorKind::WriteZero));
      total += static_cast<size_t>(req.retval);
    }
    return ok;
  }
};

inline io::Result<WriteBytes> copy_bytes(const void *buf, size_t len) {
  if (!buf && len) return err(io::Error(io::ErrorKind::InvalidInput));
  if (!fits_off_t(len)) return err(io::Error::from_errno(EOVERFLOW));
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

inline io::Result<PathStorage> make_path_storage(PathArg path) {
  if (path.is_null()) return err(io::Error(io::ErrorKind::InvalidInput));
  if (path.is_narrow()) return PathStorage::from_narrow(path.narrow_path());
  return PathStorage::from_native(Path(path.as_os_str()));
}

inline Promise<io::Result<void>> path_operation(xFsOp op, PathArg path, int mode = 0) {
  auto storage = make_path_storage(path);
  if (!storage) return failure<void>(storage.unwrap_err());
  xFsReq req{};
  req.op   = op;
  req.mode = mode;
  return submit_void(req, std::move(storage).unwrap(), PathStorage());
}

inline Promise<io::Result<void>> rename_path(PathArg old_path, PathArg new_path) {
  auto old_storage = make_path_storage(old_path);
  if (!old_storage) return failure<void>(old_storage.unwrap_err());
  auto new_storage = make_path_storage(new_path);
  if (!new_storage) return failure<void>(new_storage.unwrap_err());
#ifdef _WIN32
  if (old_storage.unwrap().is_wide() != new_storage.unwrap().is_wide())
    return failure<void>(io::Error(io::ErrorKind::InvalidInput));
#endif
  xFsReq req{};
  req.op = xFsOpRename;
  return submit_void(req, std::move(old_storage).unwrap(), std::move(new_storage).unwrap());
}

inline Promise<io::Result<File>> open_storage(PathStorage storage, int flags, int mode) {
  xFsReq req{};
  req.op    = xFsOpOpen;
  req.flags = flags;
  req.mode  = mode;
  return submit<File>(req, std::move(storage), PathStorage(), decode_file);
}

inline Promise<io::Result<File>> open_path(PathArg path, int flags, int mode) {
  auto storage = make_path_storage(path);
  if (!storage) return failure<File>(storage.unwrap_err());
  return open_storage(std::move(storage).unwrap(), flags, mode);
}

inline Promise<io::Result<Stat>> stat_path(PathArg path) {
  auto storage = make_path_storage(path);
  if (!storage) return failure<Stat>(storage.unwrap_err());
  xFsReq req{};
  req.op = xFsOpStat;
  return submit<Stat>(req, std::move(storage).unwrap(), PathStorage(), decode_stat);
}

} // namespace _

inline void File::close_sync() {
  if (is_open()) {
#ifdef _WIN32
    ::_close(m_fd);
#else
    ::close(m_fd);
#endif
  }
  m_fd = -1;
}

inline Promise<io::Result<File>> File::open(_::PathArg path) {
  return _::open_path(path, O_RDONLY, 0);
}

inline Promise<io::Result<File>> File::open(_::PathArg path, int flags, int mode) {
  return _::open_path(path, flags, mode);
}

inline Promise<io::Result<File>> File::create(_::PathArg path, int mode) {
  return _::open_path(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

inline Promise<io::Result<size_t>> File::read(void *buf, size_t len) {
  return _::cursor_advance(xFsOpRead, m_fd, buf, len, m_cursor);
}

inline Promise<io::Result<size_t>> File::write(const void *buf, size_t len) {
  return _::cursor_advance(xFsOpWrite, m_fd, const_cast<void *>(buf), len, m_cursor);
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
#ifdef _WIN32
    if (::_commit(fd) != 0) return err(io::Error::from_errno(errno));
#else
    while (::fsync(fd) != 0) {
      if (errno != EINTR) return err(io::Error::from_errno(errno));
    }
#endif
    return ok;
  });
}

inline Promise<io::Result<Stat>> File::stat() {
  return _::with_file<Stat>(m_fd, [](int fd) -> io::Result<Stat> {
#ifdef _WIN32
    struct ::_stat64 st;
    if (::_fstat64(fd, &st) != 0) return err(io::Error::from_errno(errno));
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) >
                            static_cast<uint64_t>((std::numeric_limits<off_t>::max)()))
      return err(io::Error::from_errno(EOVERFLOW));
    return ok(Stat{static_cast<off_t>(st.st_size), static_cast<int>(st.st_mode),
                   static_cast<uint64_t>(st.st_mtime), static_cast<uint64_t>(st.st_ctime)});
#else
    struct ::stat st;
    if (::fstat(fd, &st) != 0) return err(io::Error::from_errno(errno));
    return ok(Stat{st.st_size, static_cast<int>(st.st_mode), static_cast<uint64_t>(st.st_mtime),
                   static_cast<uint64_t>(st.st_ctime)});
#endif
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

inline Promise<io::Result<Stat>> stat(_::PathArg path) {
  return _::stat_path(path);
}

inline Promise<io::Result<bool>> exists(_::PathArg path) {
  return _::stat_path(path).then([](io::Result<Stat> result) -> io::Result<bool> {
    if (result) return ok(true);
    const auto error = result.unwrap_err();
    if (error.kind() == io::ErrorKind::NotFound || error.kind() == io::ErrorKind::NotDirectory)
      return ok(false);
    return err(error);
  });
}

inline Promise<io::Result<Vec<uint8_t>>> read(_::PathArg path) {
  return _::open_path(path, O_RDONLY, 0).and_then([](File file) { return file.read_all(); });
}

inline Promise<io::Result<void>> write(_::PathArg path, const void *buf, size_t len) {
  auto storage = _::make_path_storage(path);
  if (!storage) return _::failure<void>(storage.unwrap_err());
  auto bytes = _::copy_bytes(buf, len);
  if (!bytes) return _::failure<void>(bytes.unwrap_err());
  return _::open_storage(std::move(storage).unwrap(), O_WRONLY | O_CREAT | O_TRUNC, 0644)
    .and_then(_::WriteFile{std::move(bytes).unwrap()});
}

inline Promise<io::Result<void>> create_dir(_::PathArg path, int mode) {
  return _::path_operation(xFsOpMkdir, path, mode);
}

inline Promise<io::Result<void>> remove_file(_::PathArg path) {
  return _::path_operation(xFsOpUnlink, path);
}

inline Promise<io::Result<void>> remove_dir(_::PathArg path) {
  return _::path_operation(xFsOpRmdir, path);
}

inline Promise<io::Result<void>> rename(_::PathArg old_path, _::PathArg new_path) {
  return _::rename_path(old_path, new_path);
}

} // namespace fs
} // namespace xpp

#endif // XPP_FS_FILE_IMPL_H
