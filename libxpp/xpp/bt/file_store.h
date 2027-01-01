/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_FILE_STORE_H
#define XPP_BT_FILE_STORE_H

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bt/storage.h>
#include <xpp/c_string.h>
#include <xpp/fs/file.h>
#include <xpp/fs/file_adapter.h>
#include <xpp/pair.h>
#include <xpp/tree_set.h>

#include <x/base/hex.h>
#include <x/base/random.h>
#include <x/crypto/sha256.h>
#include <x/fs/directory.h>

namespace xpp {
namespace bt {
namespace _ {

inline io::Error file_error(xErrno code) {
  if (code == xErrno_SysError || code == xErrno_NotFound || code == xErrno_AlreadyExists)
    return io::Error::from_errno(errno);
  return io::Error::from_xerrno(code);
}

struct Directory {
  Directory()                             = default;
  Directory(const Directory &)            = delete;
  Directory &operator=(const Directory &) = delete;
  ~Directory() {
    xFsDirectoryClose(value);
  }

  io::Result<fs::File> open(const char *name, xFsAccess access) const {
    xFile fd = nullptr;
    auto  rc = xFsDirectoryFile(value, name, access, &fd);
    if (rc) return err(file_error(rc));
    return ok(fs::File::from_raw_fd(xFsFileFd(fd)));
  }

  xFsDirectory value = nullptr;
};

/// Directory setup, fsync and publication run on blocking workers. Directory
/// descriptors stay pinned through publication. Existing user data is read-only.
class FileSet {
public:
  explicit FileSet(PathBuf directory) : m_directory(std::move(directory)) {}

  io::Result<Prepared> prepare(Metainfo meta, const Bytes &selection, bool existing) {
    auto path = fs::_::PathStorage::from_native(m_directory.as_path());
    if (!path) return err(path.unwrap_err());
#ifdef _WIN32
    auto rc = xFsDirectoryOpenWide(m_directory.empty() ? L"." : path->wide(), &m_parent.value);
#else
    auto rc = xFsDirectoryOpen(m_directory.empty() ? "." : path->narrow(), &m_parent.value);
#endif
    if (rc) return err(file_error(rc));

    const auto &info = meta.info();
    m_name           = CString(info.name);
    m_multi          = info.multi_file;

    const auto  &hash                                 = info.v2.kind ? info.v2 : info.v1;
    char         stage[sizeof(".xbt-") + 64 + 1 + 64] = ".xbt-";
    const size_t prefix                               = sizeof(".xbt-") - 1;
    size_t       n                                    = sizeof(stage) - prefix;
    if (xHexEncode(hash.bytes, info.v2.kind ? 32 : 20, stage + prefix, &n))
      return err(io::Error(io::ErrorKind::InvalidData));
    // Publication moves the whole payload directory. A different selection
    // must never inherit files from an earlier, incomplete download.
    const auto *end = selection.data() + selection.size();
    if (std::find(selection.data(), end, 0) != end) {
      uint8_t digest[32];
      rc = xSha256(selection.data(), selection.size(), digest);
      if (rc) return err(file_error(rc));
      stage[prefix + n]   = '-';
      const size_t suffix = prefix + n + 1;
      n                   = sizeof(stage) - suffix;
      if (xHexEncode(digest, sizeof(digest), stage + suffix, &n))
        return err(io::Error(io::ErrorKind::InvalidData));
    }
    if (CStr(stage) == m_name.as_c_str()) return err(io::Error(io::ErrorKind::InvalidInput));
    rc = xFsDirectoryChild(m_parent.value, stage, true, &m_stage.value);
    if (!rc) rc = xFsDirectoryLock(m_stage.value);
    if (rc) return err(file_error(rc));

    Prepared prepared;
    prepared.persistent = true;
    auto saved          = load();
    if (!saved) return err(saved.unwrap_err());
    prepared.checkpoint = std::move(*saved);
    if (m_multi) {
      rc = xFsDirectoryChild(m_parent.value, m_name.c_str(), false, &m_payload.value);
      if (rc && rc != xErrno_NotFound) return err(file_error(rc));
      m_published = !rc;
    } else {
      auto file = m_parent.open(m_name.c_str(), xFsAccess_Read);
      if (!file && file.unwrap_err().kind() != io::ErrorKind::NotFound)
        return err(file.unwrap_err());
      m_published = file.is_ok();
    }
    if (m_published && !existing) {
      // Only a completed rename leaves a resume record with no staged
      // payload. A competing target can appear at any time before then.
      if (prepared.checkpoint.empty() || has_payload())
        return err(io::Error(io::ErrorKind::AlreadyExists));
    }
    prepared.published = m_published;
    prepared.scan      = m_published || existing || !prepared.checkpoint.empty();
    if (m_multi && !m_published) {
      rc = xFsDirectoryChild(m_stage.value, "payload", true, &m_payload.value);
      if (rc) return err(file_error(rc));
    }
    m_selection = selection;
    m_meta      = std::move(meta);
    // Reject aliases after filesystem normalization, including case folding.
    TreeSet<Identity, IdentityOrder> identities;
    m_files.reserve(info.file_count);
    for (FileId i = 0; i < info.file_count; ++i) {
      Entry       entry;
      const auto &file = *m_meta.unwrap().file(i);
      if (file.length > static_cast<uint64_t>((std::numeric_limits<off_t>::max)()))
        return err(io::Error::from_errno(EOVERFLOW));
      if (!selection.data()[i]) {
        char name[sizeof("boundary-4294967295")];
        std::snprintf(name, sizeof(name), "boundary-%u", static_cast<unsigned>(i));
        entry.path = CString(name);
      } else if (m_multi) {
        entry.path = CString(file.path);
      } else {
        entry.path = m_published ? m_name : CString("payload");
      }
      m_files.push(std::move(entry));
      if (!selection.data()[i]) continue;
      auto opened =
        directory(i).open(m_files[i].path.c_str(), m_published ? xFsAccess_Read : xFsAccess_Create);
      if (!opened) return err(opened.unwrap_err());
      auto identity = inspect(opened->raw_fd());
      if (!identity) return err(identity.unwrap_err());
      if (!identities.insert(identity->first)) return err(io::Error(io::ErrorKind::AlreadyExists));
      m_files[i].identity = identity->first;
      if (identity->second > file.length || (m_published && identity->second != file.length))
        return err(io::Error(io::ErrorKind::InvalidData));
      if (identity->second) prepared.scan = true;
      if (i < 64) m_files[i].cached = std::move(*opened);
    }
    return ok(std::move(prepared));
  }

  io::Result<fs::File> uncached(FileId id, xFsAccess access) const {
    const auto &entry = m_files[id];
    if (access != xFsAccess_Read && m_published && m_selection.data()[id])
      return err(io::Error(io::ErrorKind::PermissionDenied));
    if (access == xFsAccess_Create && m_selection.data()[id]) access = xFsAccess_Update;
    auto file = directory(id).open(entry.path.c_str(), access);
    if (!file || !m_selection.data()[id]) return file;
    auto found = inspect(file->raw_fd());
    if (!found) return err(found.unwrap_err());
    if (entry.identity != found->first) return err(io::Error(io::ErrorKind::InvalidData));
    return file;
  }

  fs::File *cached(FileId id) {
    XPP_IF_SOME(file, m_files[id].cached) {
      return &*file;
    }
    return nullptr;
  }

  io::Result<void> checkpoint(const Bytes &record) const {
    for (FileId i = 0; i < m_files.len(); ++i) {
      if (m_published && m_selection.data()[i]) continue;
      // Flushing a Windows handle needs write access. Opening for update
      // also avoids creating boundary files for pieces never requested.
      auto file = uncached(i, xFsAccess_Update);
      if (!file) {
        if (!m_selection.data()[i] && file.unwrap_err().kind() == io::ErrorKind::NotFound) continue;
        return err(file.unwrap_err());
      }
      auto synced = sync_fd(file->raw_fd());
      if (!synced) return synced;
    }
    uint8_t random[12];
    if (xRandomBytes(random, sizeof(random))) return err(io::Error(io::ErrorKind::Other));
    char   name[25];
    size_t n = sizeof(name);
    if (xHexEncode(random, sizeof(random), name, &n)) return err(io::Error(io::ErrorKind::Other));
    auto file = m_stage.open(name, xFsAccess_Exclusive);
    if (!file) return err(file.unwrap_err());
    auto saved =
      transfer(file->raw_fd(), const_cast<uint8_t *>(record.data()), record.size(), true);
    if (!saved) return saved;
    auto synced = sync_fd(file->raw_fd());
    if (!synced) return synced;
    auto rc = xFsDirectoryRename(m_stage.value, name, m_stage.value, "resume", true);
    if (!rc) rc = xFsDirectorySync(m_stage.value);
    if (rc) return err(file_error(rc));
    return ok;
  }

  io::Result<void> publish() {
    if (!m_published) {
      for (FileId i = 0; i < m_files.len(); ++i) {
        if (!m_selection.data()[i]) continue;
        auto current = uncached(i, xFsAccess_Read);
        if (!current) return err(current.unwrap_err());
        auto size = inspect(current->raw_fd());
        if (!size) return err(size.unwrap_err());
        if (size->second != m_meta.unwrap().file(i)->length)
          return err(io::Error(io::ErrorKind::InvalidData));
      }
      auto rc = xFsDirectoryRename(m_stage.value, "payload", m_parent.value, m_name.c_str(), false);
      if (rc) return err(file_error(rc));
      m_published = true;
      if (!m_multi) m_files[0].path = m_name;
    }
    auto rc = xFsDirectorySync(m_parent.value);
    if (!rc) rc = xFsDirectorySync(m_stage.value);
    if (rc) return err(file_error(rc));
    return ok;
  }

private:
  bool has_payload() const {
    if (m_multi) {
      Directory payload;
      return xFsDirectoryChild(m_stage.value, "payload", false, &payload.value) != xErrno_NotFound;
    }
    auto file = m_stage.open("payload", xFsAccess_Read);
    return file || file.unwrap_err().kind() != io::ErrorKind::NotFound;
  }

  using Identity   = Pair<uint64_t, uint64_t>;
  using Inspection = Pair<Identity, uint64_t>;
  struct IdentityOrder {
    bool operator()(const Identity &a, const Identity &b) const noexcept {
      return a.first == b.first ? a.second < b.second : a.first < b.first;
    }
  };
  struct Entry {
    CString          path;
    Identity         identity;
    Option<fs::File> cached;
  };
  static io::Result<Inspection> inspect(int fd) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION st;
    if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(_get_osfhandle(fd)), &st))
      return err(io::Error(io::ErrorKind::Other));
    uint64_t ino  = (uint64_t(st.nFileIndexHigh) << 32) | st.nFileIndexLow;
    uint64_t size = (uint64_t(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
    return ok(Inspection{Identity{st.dwVolumeSerialNumber, ino}, size});
#else
    struct stat st;
    if (::fstat(fd, &st) != 0) return err(io::Error::from_errno(errno));
    return ok(
      Inspection{Identity{static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)},
                 static_cast<uint64_t>(st.st_size)});
#endif
  }
  static io::Result<void> sync_fd(int fd) {
#ifdef _WIN32
    if (::_commit(fd)) return err(io::Error::from_errno(errno));
#else
    while (::fsync(fd)) {
      if (errno != EINTR) return err(io::Error::from_errno(errno));
    }
#endif
    return ok;
  }

  static io::Result<void> transfer(int fd, uint8_t *buffer, size_t size, bool writing) {
    size_t pos = 0;
    while (pos < size) {
      xFsReq req = {};
      req.op     = writing ? xFsOpWrite : xFsOpRead;
      req.file   = xFsFileFromFd(fd);
      req.buf    = buffer + pos;
      req.len    = size - pos;
      req.offset = static_cast<off_t>(pos);
      if (xFsReqSubmit(&req)) return err(io::Error::from_errno(req.os_error));
      if (req.retval <= 0) return err(io::Error(io::ErrorKind::UnexpectedEof));
      pos += static_cast<size_t>(req.retval);
    }
    return ok;
  }

  io::Result<Bytes> load() const {
    auto file = m_stage.open("resume", xFsAccess_Read);
    if (!file) {
      if (file.unwrap_err().kind() == io::ErrorKind::NotFound) return ok(Bytes());
      return err(file.unwrap_err());
    }
    auto size = inspect(file->raw_fd());
    if (!size) return err(size.unwrap_err());
    if (size->second > 64u * 1024u * 1024u) return ok(Bytes());
    Vec<uint8_t> data;
    data.resize(static_cast<size_t>(size->second), 0);
    auto loaded = transfer(file->raw_fd(), data.data(), data.len(), false);
    if (!loaded) return err(loaded.unwrap_err());
    return ok(Bytes::from(std::move(data)));
  }

  const Directory &directory(FileId id) const {
    if (!m_selection.data()[id]) return m_stage;
    if (m_multi) return m_payload;
    return m_published ? m_parent : m_stage;
  }

  PathBuf          m_directory;
  Directory        m_parent, m_stage, m_payload;
  CString          m_name;
  bool             m_multi     = false;
  bool             m_published = false;
  Option<Metainfo> m_meta;
  Bytes            m_selection;
  Vec<Entry>       m_files;
};

class FileStore final : public Storage {
public:
  explicit FileStore(PathBuf directory) : m_directory(std::move(directory)) {}
  Promise<io::Result<Prepared>> prepare(Metainfo meta, Span<const uint8_t> selection,
                                        bool check_existing) override {
    auto files    = Arc<FileSet>::make(m_directory);
    auto selected = Bytes::from(selection.data(), selection.size());
    return work([files, meta, selected, check_existing] {
             return files->prepare(meta, selected, check_existing);
           })
      .map_ok([this, files](Prepared value) {
        m_files = files;
        return value;
      });
  }
  Promise<io::Result<size_t>> read(FileId id, uint64_t offset, Span<uint8_t> dst) override {
    return transfer(id, offset, dst.data(), nullptr, dst.size());
  }
  Promise<io::Result<size_t>> write(FileId id, uint64_t offset, Span<const uint8_t> src) override {
    return transfer(id, offset, nullptr, src.data(), src.size());
  }
  Promise<io::Result<void>> checkpoint(Bytes bytes) override {
    auto files = Option<Arc<FileSet>>(m_files).unwrap();
    return work([files, bytes] { return files->checkpoint(bytes); });
  }
  Promise<io::Result<void>> publish() override {
    auto files = Option<Arc<FileSet>>(m_files).unwrap();
    return work([files] { return files->publish(); });
  }
  Promise<io::Result<void>> close() override {
    auto files = std::move(m_files);
    return work([files]() mutable {
      files = none;
      return io::Result<void>(ok);
    });
  }

private:
  Promise<io::Result<size_t>> transfer(FileId id, uint64_t offset, uint8_t *dst, const uint8_t *src,
                                       size_t len) {
    auto files = Option<Arc<FileSet>>(m_files).unwrap();
    auto pos   = static_cast<off_t>(offset);
    if (auto *file = files->cached(id))
      return dst ? file->read(dst, len, pos) : file->write(src, len, pos);
    xFsAccess access = src ? xFsAccess_Create : xFsAccess_Read;
    return work([files, id, access] { return files->uncached(id, access); })
      .and_then([dst, src, len, pos](fs::File file) {
        auto owner   = Arc<fs::File>::make(std::move(file));
        auto pending = dst ? owner->read(dst, len, pos) : owner->write(src, len, pos);
        return pending.then([owner](io::Result<size_t> result) { return result; });
      });
  }

  PathBuf              m_directory;
  Option<Arc<FileSet>> m_files;
};

} // namespace _
} // namespace bt
} // namespace xpp

#endif // XPP_BT_FILE_STORE_H
