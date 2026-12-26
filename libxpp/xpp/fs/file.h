/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file.h - Asynchronous file operations for C++11 and C++20.
 *
 * Filesystem failures are io::Error values. Direct I/O borrows the
 * descriptor and buffer until completion or cancellation. The bulk
 * operations own their worker state and leave the cursor unchanged.
 */

#ifndef XPP_FS_FILE_H
#define XPP_FS_FILE_H

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <xpp/io/error.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/fs/fs.h>

namespace xpp {
namespace fs {

namespace _ {

/// Borrows a native path or a narrow C string for one submission. A null
/// pointer is preserved so the operation can reject it as InvalidInput.
class PathArg {
public:
  PathArg(std::nullptr_t) : m_null(true) {}
  PathArg(Path path) : m_os(path.as_os_str()) {}
  PathArg(const PathBuf &path) : m_os(path.as_os_str()) {}
  PathArg(OsStr path) : m_os(path) {}
#ifdef _WIN32
  PathArg(const OsChar *path) : m_null(!path) {
    if (path) m_os = OsStr(path);
  }
#endif
  PathArg(const char *path) : m_narrow(path), m_null(!path) {}

  bool is_null() const noexcept {
    return m_null;
  }
  bool is_narrow() const noexcept {
    return m_narrow != nullptr;
  }
  const char *narrow_path() const noexcept {
    return m_narrow;
  }
  OsStr as_os_str() const noexcept {
    return m_os;
  }

private:
  OsStr       m_os;
  const char *m_narrow = nullptr;
  bool        m_null   = false;
};

} // namespace _

/// File metadata. File::stat() reports seconds and stat(path) reports milliseconds.
struct Stat {
  off_t    size;
  int      mode;
  uint64_t mtime;
  uint64_t ctime;
};

/// An owned descriptor with positional and cursor I/O. Paths are copied
/// during submission. The destructor closes the descriptor synchronously.
class File {
public:
  static Promise<io::Result<File>> open(_::PathArg path);
  static Promise<io::Result<File>> open(_::PathArg path, int flags, int mode = 0644);
  /// Create or truncate a file and open it for writing.
  static Promise<io::Result<File>> create(_::PathArg path, int mode = 0644);

  /// Adopt a descriptor without duplicating it. The logical cursor starts at zero.
  static File from_raw_fd(int fd) {
    return File(fd);
  }

  File() = default;
  File(File &&other) noexcept : m_fd(other.m_fd), m_cursor(other.m_cursor) {
    other.m_fd     = -1;
    other.m_cursor = 0;
  }
  File &operator=(File &&other) noexcept {
    if (this != &other) {
      close_sync();
      m_fd           = other.m_fd;
      m_cursor       = other.m_cursor;
      other.m_fd     = -1;
      other.m_cursor = 0;
    }
    return *this;
  }
  File(const File &)            = delete;
  File &operator=(const File &) = delete;

  ~File() {
    close_sync();
  }

  /// Serialize cursor operations. The cursor advances by the successful byte
  /// count on consumption. Keep this File open and in place until then.
  Promise<io::Result<size_t>> read(void *buf, size_t len);
  Promise<io::Result<size_t>> write(const void *buf, size_t len);

  /// Positional I/O leaves the cursor unchanged. A read at EOF returns Ok(0).
  /// Keep the descriptor open and the buffer alive until the operation settles.
  Promise<io::Result<size_t>> read(void *buf, size_t len, off_t offset);
  Promise<io::Result<size_t>> write(const void *buf, size_t len, off_t offset);

  Promise<io::Result<size_t>> read(Span<uint8_t> buf, off_t offset) {
    return read(buf.data(), buf.size(), offset);
  }
  Promise<io::Result<size_t>> write(Span<const uint8_t> buf, off_t offset) {
    return write(buf.data(), buf.size(), offset);
  }
  /// Positional writes borrow the text through completion or cancellation.
  Promise<io::Result<size_t>> write(Str text, off_t offset) {
    return write(text.as_bytes(), offset);
  }
  Promise<io::Result<size_t>> write(const String &text, off_t offset) {
    return write(text.as_str(), offset);
  }
  Promise<io::Result<size_t>> write(const String &&, off_t) = delete;

  /// Transfer ownership immediately. Dropping the promise still closes the
  /// descriptor. Closing a closed handle succeeds.
  Promise<io::Result<void>> close();

  /// Each of the following operations duplicates the descriptor at submission.
  /// The original File may then be moved, closed or destroyed.
  Promise<io::Result<void>> sync_all();
  Promise<io::Result<Stat>> stat();

  /// Read from offset zero up to the size observed by fstat. Errors after
  /// partial progress are reported as Err. Use this for arbitrary bytes.
  Promise<io::Result<Vec<uint8_t>>> read_all();
  /// Read from offset zero and validate UTF-8. Invalid text returns InvalidData.
  Promise<io::Result<String>> read_to_string();

  /// Copy the input before returning and retry short writes at offset zero.
  Promise<io::Result<void>> write_all(const void *buf, size_t len);
  Promise<io::Result<void>> write_all(Str text) {
    return write_all(text.as_bytes().data(), text.len());
  }
  Promise<io::Result<void>> write_all(const String &text) {
    return write_all(text.as_str());
  }
  Promise<io::Result<void>> write_all(const char *text) {
    if (!text) return xpp::resolve(io::Result<void>(err, io::Error(io::ErrorKind::InvalidInput)));
    return write_all(text, std::strlen(text));
  }

  int raw_fd() const {
    return m_fd;
  }
  bool is_open() const {
    return m_fd >= 0;
  }

private:
  int   m_fd     = -1;
  off_t m_cursor = 0;

  explicit File(int fd) : m_fd(fd) {}
  void close_sync();
};

/// Path metadata uses milliseconds since the Unix epoch, with second resolution.
Promise<io::Result<Stat>> stat(_::PathArg path);
/// Missing paths resolve to Ok(false). Other failures, including access errors, propagate.
Promise<io::Result<bool>> exists(_::PathArg path);
/// Open and read the contents from offset zero.
Promise<io::Result<Vec<uint8_t>>> read(_::PathArg path);
/// Copy the input before returning, create or truncate the file, and write the data.
Promise<io::Result<void>> write(_::PathArg path, const void *buf, size_t len);
Promise<io::Result<void>> create_dir(_::PathArg path, int mode = 0755);
Promise<io::Result<void>> remove_file(_::PathArg path);
Promise<io::Result<void>> remove_dir(_::PathArg path);
Promise<io::Result<void>> rename(_::PathArg old_path, _::PathArg new_path);

} // namespace fs
} // namespace xpp

#include <xpp/fs/file_impl.h>

#endif // XPP_FS_FILE_H
