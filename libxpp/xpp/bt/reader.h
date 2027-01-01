/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_READER_H
#define XPP_BT_READER_H

#include <algorithm>
#include <cstring>
#include <utility>

#include <xpp/bt/state.h>
#include <xpp/io/utils.h>

namespace xpp {
namespace bt {
namespace _ {

inline Promise<Result<Bytes>> read_at(const Arc<Lease> &lease, TorrentId id, FileId file,
                                      uint64_t offset, size_t len, ReadOptions options) {
  auto call    = Arc<Call>::make(Operation::Read, id);
  call->file   = file;
  call->offset = offset;
  call->size   = len;
  call->due    = options.due_ns;
  return submit(lease, call).map_ok([call] { return std::move(call->data); });
}

struct Cursor {
  Cursor(Arc<Lease> owner, TorrentId torrent, FileId index, uint64_t start, uint64_t end)
      : lease(std::move(owner)), id(torrent), file(index), position(start), length(end) {}
  Arc<Lease>    lease;
  TorrentId     id;
  FileId        file;
  sys::_::Mutex gate;
  uint64_t      position;
  uint64_t      length;
  bool          busy = false;
};

class CursorRead : public xpp::_::PromiseNode<io::Result<size_t>> {
public:
  CursorRead(Arc<Cursor> cursor, void *dst, size_t len)
      : m_cursor(std::move(cursor)), m_dst(dst), m_len(len) {}
  ~CursorRead() override {
    m_pending.reset();
    if (m_acquired) release(0);
  }
  Option<io::Result<size_t>> poll(const PromiseContext &cx) override {
    if (!m_pending) {
      if (!m_dst && m_len) return io::Result<size_t>(err, io::Error(io::ErrorKind::InvalidInput));
      Lock lock(m_cursor->gate);
      if (m_cursor->busy) return io::Result<size_t>(err, io::Error::from_xerrno(xErrno_Busy));
      m_cursor->busy = m_acquired = true;
      uint64_t offset             = m_cursor->position;
      lock.unlock();
      m_pending = xpp::_::_extract_node(
        read_at(m_cursor->lease, m_cursor->id, m_cursor->file, offset, m_len, ReadOptions()),
        "empty BT read");
    }
    auto result = m_pending->poll(cx);
    if (!result) return none;
    auto &bytes = result.unwrap();
    if (!bytes) {
      auto error = bytes.unwrap_err();
      release(0);
      return io::Result<size_t>(err, error.system_error ? io::Error::from_errno(error.system_error)
                                                        : io::Error::from_xerrno(error.cause));
    }
    size_t len = bytes->size();
    if (len) std::memcpy(m_dst, bytes->data(), len);
    release(len);
    return io::Result<size_t>(ok, len);
  }

private:
  void release(size_t count) {
    Lock lock(m_cursor->gate);
    m_cursor->position += count;
    m_cursor->busy = m_acquired = false;
  }
  Arc<Cursor>                           m_cursor;
  void                                 *m_dst;
  size_t                                m_len;
  bool                                  m_acquired = false;
  xpp::_::OwnPromiseNode<Result<Bytes>> m_pending;
};

} // namespace _

/// Move-only cursor. The first poll reserves the cursor. Only delivery copies
/// into dst and advances it. Dropping the read immediately releases dst.
class Reader {
public:
  Reader(Reader &&) noexcept            = default;
  Reader &operator=(Reader &&) noexcept = default;

  Promise<io::Result<size_t>> read(void *dst, size_t len) {
    return xpp::_::make_pending<io::Result<size_t>, _::CursorRead>(nullptr, m_cursor, dst, len);
  }

  Result<void> seek(uint64_t offset) {
    _::Lock lock(m_cursor->gate);
    if (m_cursor->busy) return err(Error(ErrorKind::Busy, xErrno_Busy));
    if (offset > m_cursor->length) return err(Error(ErrorKind::InvalidArgument));
    m_cursor->position = offset;
    return ok;
  }

  uint64_t position() const {
    _::Lock lock(m_cursor->gate);
    return m_cursor->position;
  }

private:
  friend class Torrent;
  explicit Reader(Arc<_::Cursor> cursor) : m_cursor(std::move(cursor)) {}
  Arc<_::Cursor> m_cursor;
};

} // namespace bt
} // namespace xpp
#endif // XPP_BT_READER_H
