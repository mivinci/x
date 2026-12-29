/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_EXAMPLES_DROP_FILES_H
#define XPP_EXAMPLES_DROP_FILES_H

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/c_string.h>
#include <xpp/fs/file.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sys/mutex.h>
#include <xpp/vec.h>

namespace example {

class DropFiles {
public:
  DropFiles() = default;
  ~DropFiles() {
    reset();
  }

  DropFiles(const DropFiles &)            = delete;
  DropFiles &operator=(const DropFiles &) = delete;

  xpp::io::Result<void> open(const xpp::Option<xpp::PathBuf> &source,
                             const xpp::Option<xpp::PathBuf> &destination) {
    xpp::Option<xpp::Arc<Source>> opened;
    if (source) {
      auto path = source.unwrap().as_path().to_c_string();
      if (!path) return xpp::err(invalid());
      int fd;
      do {
        fd = ::open(path.unwrap().c_str(), O_RDONLY | O_NONBLOCK);
      } while (fd < 0 && errno == EINTR);
      if (fd < 0) return xpp::err(xpp::io::Error::from_errno(errno));
      xpp::fs::File file = xpp::fs::File::from_raw_fd(fd);
      struct ::stat st;
      if (::fstat(fd, &st) != 0) return xpp::err(xpp::io::Error::from_errno(errno));
      if (!S_ISREG(st.st_mode))
        return xpp::err(xpp::io::Error(S_ISDIR(st.st_mode) ? xpp::io::ErrorKind::IsDirectory
                                                           : xpp::io::ErrorKind::InvalidInput));
      if (st.st_size < 0) return xpp::err(invalid());
      opened =
        xpp::some(xpp::Arc<Source>::make(std::move(file), static_cast<uint64_t>(st.st_size)));
    }

    xpp::Option<xpp::CString> destination_path;
    if (destination) {
      auto path = destination.unwrap().as_path().to_c_string();
      if (!path || path.unwrap().empty()) return xpp::err(invalid());
      destination_path = xpp::some(std::move(path).unwrap());
      struct ::stat st;
      if (::lstat(destination_path.unwrap().c_str(), &st) == 0)
        return xpp::err(xpp::io::Error::from_errno(EEXIST));
      if (errno != ENOENT) return xpp::err(xpp::io::Error::from_errno(errno));
    }

    reset();
    m_source      = std::move(opened);
    m_destination = std::move(destination_path);
    return xpp::ok;
  }

  xpp::io::Result<void> open(const char *source, const char *destination) {
    xpp::Option<xpp::PathBuf> source_path;
    xpp::Option<xpp::PathBuf> destination_path;
    if (source) source_path = xpp::some(xpp::PathBuf(source));
    if (destination) destination_path = xpp::some(xpp::PathBuf(destination));
    return open(source_path, destination_path);
  }

  uint64_t source_size() const {
    const auto *source = m_source.as_deref();
    return source ? source->size : 0;
  }

  xpp::Promise<xpp::io::Result<xpp::Bytes>> read(uint64_t offset, size_t length) {
    auto held = m_source;
    if (!held) return xpp::resolve(xpp::io::Result<xpp::Bytes>(xpp::err, invalid()));
    auto source = held.take();
    if (offset > source->size || static_cast<uint64_t>(length) > source->size - offset)
      return xpp::resolve(xpp::io::Result<xpp::Bytes>(xpp::err, invalid()));
    if (length == 0) return xpp::resolve(xpp::io::Result<xpp::Bytes>(xpp::ok, xpp::Bytes()));
    xpp::Vec<uint8_t> buffer;
    if (buffer.try_resize(length, 0).is_err())
      return xpp::resolve(
        xpp::io::Result<xpp::Bytes>(xpp::err, xpp::io::Error(xpp::io::ErrorKind::OutOfMemory)));
    return xpp::work(ReadTask(std::move(source), offset, length, std::move(buffer)));
  }

  xpp::io::Result<uint64_t> begin(const xpp::String &id, uint64_t size) {
    if (auto *writer = m_writer.as_deref()) {
      auto guard = writer->lock();
      if (guard->id != id || guard->declared_size != size) return xpp::err(invalid());
      // A reconnect resumes at the last committed byte. A queued write
      // from the previous session must not run after this snapshot.
      ++guard->epoch;
      return xpp::ok(guard->total);
    }

    if (id.empty() || !m_destination ||
        size > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
      return xpp::err(invalid());
    struct ::stat st;
    if (::lstat(m_destination.unwrap().c_str(), &st) == 0)
      return xpp::err(xpp::io::Error::from_errno(EEXIST));
    if (errno != ENOENT) return xpp::err(xpp::io::Error::from_errno(errno));

    static const char suffix[]    = ".xpp-drop-XXXXXX";
    size_t            directory   = 0;
    const auto        destination = m_destination.unwrap().as_bytes();
    for (size_t i = 0; i < destination.size(); ++i)
      if (destination[i] == '/') directory = i + 1;
    xpp::Vec<char> temp;
    if (temp.try_resize(directory + sizeof(suffix), '\0').is_err())
      return xpp::err(xpp::io::Error(xpp::io::ErrorKind::OutOfMemory));
    if (directory) std::memcpy(temp.data(), destination.data(), directory);
    std::memcpy(temp.data() + directory, suffix, sizeof(suffix));
    int fd = ::mkstemp(temp.data());
    if (fd < 0) return xpp::err(xpp::io::Error::from_errno(errno));

    auto writer = xpp::Arc<Writer>::make(xpp::fs::File::from_raw_fd(fd), m_destination.unwrap(),
                                         std::move(temp), id, size);
    m_writer    = xpp::some(std::move(writer));
    return xpp::ok(0);
  }

  xpp::Promise<xpp::io::Result<uint64_t>> append(xpp::Bytes bytes) {
    auto held = m_writer;
    if (!held) return xpp::resolve(xpp::io::Result<uint64_t>(xpp::err, invalid()));
    auto     writer = held.take();
    uint64_t epoch;
    {
      auto guard = writer->lock();
      if (guard->published ||
          static_cast<uint64_t>(bytes.size()) > guard->declared_size - guard->total)
        return xpp::resolve(xpp::io::Result<uint64_t>(xpp::err, invalid()));
      epoch = guard->epoch;
    }
    return xpp::work(AppendTask(std::move(writer), std::move(bytes), epoch));
  }

  xpp::Promise<xpp::io::Result<void>> finish() {
    auto held = m_writer;
    if (!held) return xpp::resolve(xpp::io::Result<void>(xpp::err, invalid()));
    auto writer = held.take();
    auto guard  = writer->lock();
    if (guard->published) return xpp::resolve(xpp::io::Result<void>(xpp::ok));
    if (guard->total != guard->declared_size)
      return xpp::resolve(
        xpp::io::Result<void>(xpp::err, xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof)));

    // sync_all duplicates the descriptor at submission. A slow fsync
    // must not hold the writer lock across a reconnect or cancellation.
    const auto epoch = guard->epoch;
    return guard->file.sync_all().and_then([writer, epoch]() -> xpp::io::Result<void> {
      auto state = writer->lock();
      if (state->epoch != epoch) return xpp::err(invalid());
      if (state->published) return xpp::ok;
      // Linking in the target directory publishes once without replacing
      // a file that another process might have created during the upload.
      if (::link(state->temp.data(), state->destination.c_str()) != 0)
        return xpp::err(xpp::io::Error::from_errno(errno));
      state->published = true;
      if (::unlink(state->temp.data()) == 0) state->temp.clear();
      state->file = xpp::fs::File();
      return xpp::ok;
    });
  }

  bool has_upload() const {
    return m_writer.is_some();
  }

  bool published() {
    return m_writer && m_writer.as_deref()->lock()->published;
  }

  enum class CancelResult {
    NoMatch,
    Cancelled,
    Published
  };

  // The server loop owns the writer slot. Check the ID and invalidate queued
  // writes under the same lock that decides whether finish() can publish.
  CancelResult cancel(xpp::Str id) {
    if (!m_writer) return CancelResult::NoMatch;
    {
      auto guard = m_writer.as_deref()->lock();
      if (guard->id.as_str() != id) return CancelResult::NoMatch;
      if (guard->published) return CancelResult::Published;
      guard->invalidate();
    }
    m_writer = xpp::none;
    return CancelResult::Cancelled;
  }

  void reset() {
    if (!m_writer) return;
    auto writer = m_writer.take();
    writer->lock()->invalidate();
  }

private:
  static xpp::io::Error invalid() {
    return xpp::io::Error(xpp::io::ErrorKind::InvalidInput);
  }

  struct Source {
    Source(xpp::fs::File file, uint64_t size) : file(std::move(file)), size(size) {}
    xpp::fs::File file;
    uint64_t      size;
  };

  struct WriterState {
    WriterState(xpp::fs::File file, const xpp::CString &destination, xpp::Vec<char> temp,
                const xpp::String &id, uint64_t size)
        : file(std::move(file)), destination(destination), temp(std::move(temp)), id(id),
          declared_size(size) {}
    ~WriterState() {
      if (!temp.empty()) ::unlink(temp.data());
    }

    void invalidate() {
      ++epoch;
      if (!temp.empty()) {
        ::unlink(temp.data());
        temp.clear();
      }
      file = xpp::fs::File();
    }

    xpp::fs::File  file;
    xpp::CString   destination;
    xpp::Vec<char> temp;
    xpp::String    id;
    uint64_t       declared_size = 0;
    uint64_t       total         = 0;
    uint64_t       epoch         = 1;
    bool           published     = false;
  };

  using Writer = xpp::sys::Mutex<WriterState>;

  struct ReadTask {
    ReadTask(xpp::Arc<Source> source, uint64_t offset, size_t length, xpp::Vec<uint8_t> buffer)
        : source(std::move(source)), offset(offset), length(length), buffer(std::move(buffer)) {}

    xpp::io::Result<xpp::Bytes> operator()() {
      size_t done = 0;
      while (done < length) {
        const auto at = static_cast<off_t>(offset + static_cast<uint64_t>(done));
        ssize_t    n  = ::pread(source->file.raw_fd(), buffer.data() + done, length - done, at);
        if (n < 0) {
          if (errno == EINTR) continue;
          return xpp::err(xpp::io::Error::from_errno(errno));
        }
        if (n == 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::UnexpectedEof));
        done += static_cast<size_t>(n);
      }
      return xpp::ok(xpp::Bytes::from(std::move(buffer)));
    }

    xpp::Arc<Source>  source;
    uint64_t          offset;
    size_t            length;
    xpp::Vec<uint8_t> buffer;
  };

  struct AppendTask {
    AppendTask(xpp::Arc<Writer> writer, xpp::Bytes bytes, uint64_t epoch)
        : writer(std::move(writer)), bytes(std::move(bytes)), epoch(epoch) {}

    xpp::io::Result<uint64_t> operator()() {
      auto guard = writer->lock();
      if (guard->epoch != epoch || guard->published || !guard->file.is_open() ||
          static_cast<uint64_t>(bytes.size()) > guard->declared_size - guard->total)
        return xpp::err(invalid());
      size_t done = 0;
      while (done < bytes.size()) {
        ssize_t n = ::pwrite(guard->file.raw_fd(), bytes.data() + done, bytes.size() - done,
                             static_cast<off_t>(guard->total));
        if (n < 0) {
          if (errno == EINTR) continue;
          return xpp::err(xpp::io::Error::from_errno(errno));
        }
        if (n == 0) return xpp::err(xpp::io::Error(xpp::io::ErrorKind::WriteZero));
        done += static_cast<size_t>(n);
        guard->total += static_cast<uint64_t>(n);
      }
      return xpp::ok(guard->total);
    }

    xpp::Arc<Writer> writer;
    xpp::Bytes       bytes;
    uint64_t         epoch;
  };

  xpp::Option<xpp::Arc<Source>> m_source;
  xpp::Option<xpp::CString>     m_destination;
  xpp::Option<xpp::Arc<Writer>> m_writer;
};

} // namespace example

#endif // XPP_EXAMPLES_DROP_FILES_H
