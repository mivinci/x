/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file.h - xpp::fs::File: Promise-based async file I/O.
 *
 * Wraps libx's xfs module (thread-pool-offloaded filesystem operations)
 * into Promise-returning methods that compose with .then(), co_await,
 * all(), and race().
 *
 * Design: pread/pwrite with explicit offset (no seek), plus an internal
 * cursor for the overloads without an offset. RAII destructor closes
 * synchronously. Buffer overloads: void*+size (base) and Span<uint8_t>
 * (type-safe). A negative transfer count indicates an error (it is not
 * an errno). Keep the File and borrowed buffers alive until each direct
 * read or write has completed or its promise has been dropped. Serialize
 * cursor operations and drive each one before starting the next.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_FS_FILE_H
#define XPP_FS_FILE_H

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/vec.h>

#include <x/fs/fs.h>

namespace xpp {
namespace fs {

/* ── Stat ──────────────────────────────────────────────────────────── */

/** @brief File metadata returned by stat() or File::stat(). */
struct Stat {
  off_t    size;  ///< File size in bytes; -1 is the error sentinel.
  int      mode;  ///< Raw st_mode permissions and file-type bits.
  uint64_t mtime; ///< Modification time: File::stat() seconds; stat(path) milliseconds.
  uint64_t ctime; ///< Status-change time: File::stat() seconds; stat(path) milliseconds.
};

/* ── File ──────────────────────────────────────────────────────────── */

namespace _ {
class FsOpenAdapter;
}

/** @brief Promise-based async file handle with positional and cursor I/O. */
class File {
public:
  /** @brief Open a file for reading (O_RDONLY, mode 0).
   *  @param path Filesystem path.
   *  @return Promise resolving to an open File on success, or a closed File
   *          (is_open() false, raw_fd() -1) when the OS open fails. */
  static Promise<File> open(const char *path);

  /** @brief Open a file with custom flags and mode.
   *  @param path Filesystem path.
   *  @param flags Open flags (O_RDONLY, O_WRONLY, O_RDWR, etc.).
   *  @param mode Permission mode (default 0644).
   *  @return Promise resolving to an open File on success, or a closed File
   *          (is_open() false, raw_fd() -1) when the OS open fails. */
  static Promise<File> open(const char *path, int flags, int mode = 0644);

  /** @brief Create a new file (or truncate an existing one) for writing.
   *  Uses O_WRONLY | O_CREAT | O_TRUNC.
   *  @param path Filesystem path.
   *  @param mode Permission mode (default 0644).
   *  @return Promise resolving to an open File on success, or a closed File
   *          (is_open() false, raw_fd() -1) when the OS open fails. */
  static Promise<File> create(const char *path, int mode = 0644);

  /** @brief Wrap an existing raw file descriptor in a File handle.
   *  Takes ownership without duplicating the descriptor. Any non-negative
   *  integer is treated as open without validating it; -1 is closed. The
   *  cursor starts at 0, not at the descriptor's current kernel position.
   *  @param fd A valid file descriptor, or -1 for an invalid/closed handle.
   *  @return A File that takes ownership of the descriptor. */
  static File from_raw_fd(int fd);

  File() = default;
  File(File &&o) noexcept : m_fd(o.m_fd), m_open(o.m_open), m_cursor(o.m_cursor) {
    o.m_fd     = -1;
    o.m_open   = false;
    o.m_cursor = 0;
  }
  File &operator=(File &&o) noexcept {
    if (this != &o) {
      close_sync();
      m_fd       = o.m_fd;
      m_open     = o.m_open;
      m_cursor   = o.m_cursor;
      o.m_fd     = -1;
      o.m_open   = false;
      o.m_cursor = 0;
    }
    return *this;
  }
  File(const File &)            = delete;
  File &operator=(const File &) = delete;

  ~File() {
    close_sync();
  }

  /** @brief Read at the file's internal cursor using pread.
   *  The cursor is sampled when called and advances by the positive byte
   *  count when the promise is driven to completion. A short read returns
   *  fewer bytes. The buffer is borrowed and must remain writable and alive
   *  until completion or promise destruction. Calls on a closed handle
   *  resolve immediately to -1; worker failures resolve to -xErrno, not
   *  -errno. Keep this File open and unmoved while the request is pending.
   *  @param buf Destination buffer.
   *  @param len Maximum bytes to read.
   *  @return Promise resolving to bytes read, or a negative error. */
  Promise<ssize_t> read(void *buf, size_t len);

  /** @brief Write at the file's internal cursor using pwrite.
   *  The cursor is sampled when called and advances by the positive byte
   *  count when the promise is driven to completion. A short write returns
   *  fewer bytes. The source buffer is borrowed and must remain readable and
   *  unchanged until completion or promise destruction. Calls on a closed
   *  handle resolve immediately to -1; worker failures resolve to -xErrno,
   *  not -errno. Keep this File open and unmoved while the request is pending.
   *  @param buf Source buffer.
   *  @param len Bytes to write.
   *  @return Promise resolving to bytes written, or a negative error. */
  Promise<ssize_t> write(const void *buf, size_t len);

  /** @brief Read at an explicit offset without affecting the cursor.
   *  The destination buffer is borrowed until completion or promise
   *  destruction. Keep the File open and unmoved while the request is pending.
   *  @param buf Destination buffer.
   *  @param len Maximum bytes to read.
   *  @param offset File offset to read from.
   *  @return Promise resolving to bytes read, or -xErrno on failure. */
  Promise<ssize_t> read(void *buf, size_t len, off_t offset);
  /** @overload */
  Promise<ssize_t> read(Span<uint8_t> buf, off_t offset) {
    return read(buf.data(), buf.size(), offset);
  }

  /** @brief Write at an explicit offset without affecting the cursor.
   *  The source buffer is borrowed until completion or promise destruction.
   *  Keep the File open and unmoved while the request is pending.
   *  @param buf Source buffer.
   *  @param len Bytes to write.
   *  @param offset File offset to write to.
   *  @return Promise resolving to bytes written, or -xErrno on failure. */
  Promise<ssize_t> write(const void *buf, size_t len, off_t offset);
  /** @overload */
  Promise<ssize_t> write(Span<const uint8_t> buf, off_t offset) {
    return write(buf.data(), buf.size(), offset);
  }
  /** @overload */
  Promise<ssize_t> write(const std::string &s, off_t offset) {
    return write(s.data(), s.size(), offset);
  }

  /** @brief Close the file asynchronously.
   *  Marks the handle closed immediately (is_open() false, raw_fd() -1)
   *  and hands the descriptor to the close request. Returns an already-ready
   *  promise if the handle is already closed. The promise resolves when the
   *  close succeeds and rejects with std::runtime_error on failure. If the
   *  promise is dropped or the loop is destroyed first, the descriptor is
   *  still closed synchronously.
   *  @return Promise that resolves when the close completes. */
  Promise<void> close();

  /** @brief Flush all pending data to disk on a worker thread.
   *  Uses a duplicated descriptor, so the File may be closed or destroyed
   *  after this call returns. Duplication throws std::system_error on failure.
   *  An fsync failure rejects the promise with std::system_error.
   *  @return Promise that resolves when fsync completes. */
  Promise<void> sync_all();

  /** @brief Retrieve metadata for the open file with fstat.
   *  Returns mtime/ctime as st_mtime/st_ctime seconds. On an invalid handle
   *  or fstat failure, resolves to the sentinel {-1, 0, 0, 0}. Uses a
   *  duplicated descriptor, so the File may be closed or destroyed after
   *  this call returns. A descriptor-duplication failure throws
   *  std::system_error synchronously.
   *  @return Promise resolving to a Stat struct, or size=-1 on error. */
  Promise<Stat> stat();

  /** @brief Read the entire file from offset 0 into a byte vector.
   *  Uses fstat size followed by a pread loop on a duplicated descriptor.
   *  Does not affect the cursor. fstat/read failures yield an empty or
   *  truncated vector with no error indication; file growth after fstat is
   *  not included. The File may be closed or destroyed after this call
   *  returns.
   *  @return Promise resolving to the file's contents. */
  Promise<Vec<uint8_t>> read_all();

  /** @brief Read the entire file from offset 0 into a byte string.
   *  Same pread loop and error behavior as read_all(); bytes are not
   *  validated or converted as UTF-8. Does not affect the cursor.
   *  @return Promise resolving to the file's contents as a string. */
  Promise<std::string> read_to_string();

  /** @brief Copy input and write it from offset 0 using a worker-thread pwrite loop.
   *  The input is copied synchronously before the work promise is submitted,
   *  so the caller may reuse it after this call returns. It always writes
   *  from offset 0, ignores the internal cursor, and does not advance it.
   *  Descriptor duplication can throw std::system_error synchronously. A
   *  failed or stalled pwrite rejects the promise with std::system_error.
   *  @param buf Source buffer.
   *  @param len Total bytes to write.
   *  @return Promise that resolves when all data has been written. */
  Promise<void> write_all(const void *buf, size_t len);
  /** @overload */
  Promise<void> write_all(const std::string &s) {
    return write_all(s.data(), s.size());
  }

  /** @brief Return the underlying raw file descriptor (-1 when closed/moved-from). */
  int raw_fd() const {
    return m_fd;
  }
  /** @brief Return whether this handle considers its descriptor owned and open.
   *  True after a successful open/create or from_raw_fd(non-negative fd);
   *  false for a default, failed-open, moved-from or close()-marked handle.
   *  This is wrapper state, not an OS health check; close() clears it before
   *  the asynchronous close completes. */
  bool is_open() const {
    return m_open;
  }

private:
  int   m_fd     = -1;
  bool  m_open   = false;
  off_t m_cursor = 0;

  explicit File(int fd) : m_fd(fd), m_open(fd >= 0) {}
  /** @brief Synchronously close (used by destructor and move-assignment). */
  void close_sync();

  friend class _::FsOpenAdapter;
};

/* ── Free functions ────────────────────────────────────────────────── */

/** @brief Get file metadata by path.
 *  Unlike File::stat(), mtime/ctime are milliseconds since the Unix epoch.
 *  Any stat failure resolves to the sentinel {-1, 0, 0, 0}. Path bytes are
 *  copied during submission, so the caller may reuse the string after the
 *  call returns.
 *  @param path Filesystem path.
 *  @return Promise resolving to a Stat struct, or size=-1 on error. */
Promise<Stat> stat(const char *path);

/** @brief Check whether a file exists at the given path.
 *  Follows symlinks and treats directories as existing. Any stat failure,
 *  including a permission error, returns false.
 *  @param path Filesystem path.
 *  @return Promise resolving to true if the file exists. */
Promise<bool> exists(const char *path);

/** @brief Read an entire file into a byte vector.
 *  Opens read-only and reads from offset 0. Any open, fstat or read failure
 *  resolves to an empty or truncated vector without an error indication.
 *  @param path Filesystem path.
 *  @return Promise resolving to the file's contents. */
Promise<Vec<uint8_t>> read(const char *path);

/** @brief Copy a buffer, create/truncate the file, and write it from offset 0.
 *  The input is copied synchronously. Creation failure rejects the promise
 *  with std::runtime_error. A write failure produces std::system_error.
 *  @param path Filesystem path.
 *  @param buf Source buffer.
 *  @param len Bytes to write.
 *  @return Promise that resolves when the write completes. */
Promise<void> write(const char *path, const void *buf, size_t len);

/** @brief Create a directory.
 *  OS failures reject the promise with std::runtime_error.
 *  @param path Directory path.
 *  @param mode Permission mode (default 0755).
 *  @return Promise that resolves when the directory is created. */
Promise<void> create_dir(const char *path, int mode = 0755);

/** @brief Remove (unlink) a file.
 *  OS failures reject the promise with std::runtime_error.
 *  @param path Filesystem path.
 *  @return Promise that resolves when the file is removed. */
Promise<void> remove_file(const char *path);

/** @brief Remove an empty directory.
 *  OS failures, including a non-empty directory, reject with std::runtime_error.
 *  @param path Directory path.
 *  @return Promise that resolves when the directory is removed. */
Promise<void> remove_dir(const char *path);

/** @brief Rename a file or directory.
 *  OS failures reject the promise with std::runtime_error.
 *  @param old_path Current path.
 *  @param new_path New path.
 *  @return Promise that resolves when the rename completes. */
Promise<void> rename(const char *old_path, const char *new_path);

} // namespace fs
} // namespace xpp

/* ── Inline implementations (included after declarations) ──────────── */

#include <xpp/fs/file_impl.h>

#endif // XPP_FS_FILE_H
