/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_TORRENT_H
#define XPP_BT_TORRENT_H

#include <utility>

#include <xpp/bt/reader.h>

namespace xpp {
namespace bt {

/// A reference to a registered torrent. Dropping a handle releases its
/// interest. remove() is the explicit operation that retires the task.
class Torrent {
public:
  TorrentId id() const noexcept {
    return m_record->id;
  }

  Stats stats() const {
    _::Lock lock(m_record->gate);
    return m_record->stats;
  }

  /// First item is the current snapshot. Slow observers see the latest version.
  /// Cancelling next() withdraws only that wait. The stream remains usable.
  /// The subscription keeps the client alive until dropped or a terminal delivery.
  Stream<Stats> states() const {
    return xpp::_::make_stream<Stats, _::States>(m_lease, m_record);
  }

  /// Observe verified metadata without reserving a command slot. The record
  /// retains the immutable file table through delivery, even after removal.
  Promise<Result<Metainfo>> metadata() const {
    auto record = m_record;
    return observe(_::Milestone::Metadata).map_ok([record] { return record->meta.unwrap(); });
  }

  /// Wait for a verified prefix from offset. A successful empty result means
  /// EOF or a zero-length request. Cancellation withdraws just this demand.
  Promise<Result<Bytes>> read_at(FileId file, uint64_t offset, size_t max_bytes,
                                 ReadOptions options = {}) const {
    return _::read_at(m_lease, id(), file, offset, max_bytes, options);
  }

  Result<Reader> reader(FileId file, uint64_t offset = 0) const {
    _::Lock lock(m_record->gate);
    if (m_lease->state->closing) return err(Error(ErrorKind::Closed, xErrno_Cancelled));
    if (m_record->stats.state >= xBtState_Removing)
      return err(Error(ErrorKind::Removed, xErrno_NotFound));
    if (m_record->stats.state == xBtState_Failed) return err(Error(m_record->stats.error));
    if (!m_record->meta) return err(Error(ErrorKind::MetadataPending, xErrno_Again));
    lock.unlock();
    auto length = m_record->file_length(file, offset);
    if (!length) return err(length.unwrap_err());
    return ok(Reader(Arc<_::Cursor>::make(m_lease, id(), file, offset, *length)));
  }

  /// Commands start on their first poll. Once accepted they drain even if
  /// the caller goes away. Removal preserves both staged and published data.
  Promise<Result<void>> pause() const {
    return command(_::Operation::Pause);
  }
  Promise<Result<void>> resume() const {
    return command(_::Operation::Resume);
  }
  Promise<Result<void>> remove() const {
    return command(_::Operation::Remove);
  }
  /// Wait across pauses. Dropping this promise withdraws just this wait.
  Promise<Result<void>> finished() const {
    return observe(_::Milestone::Finished);
  }

private:
  friend class Client;
  Torrent(Arc<_::Lease> lease, Arc<_::Record> record)
      : m_lease(std::move(lease)), m_record(std::move(record)) {}
  Promise<Result<void>> command(_::Operation op) const {
    return _::submit(m_lease, Arc<_::Call>::make(op, id()));
  }
  Promise<Result<void>> observe(_::Milestone goal) const {
    return xpp::_::make_pending<Result<void>, _::Observe>(nullptr, m_lease, m_record, goal);
  }
  Arc<_::Lease>  m_lease;
  Arc<_::Record> m_record;
};

} // namespace bt
} // namespace xpp

#endif // XPP_BT_TORRENT_H
