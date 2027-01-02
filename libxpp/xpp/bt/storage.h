/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_STORAGE_H
#define XPP_BT_STORAGE_H

#include <xpp/bt/types.h>
#include <xpp/io/error.h>
#include <xpp/own.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/span.h>
#include <xpp/vec.h>

namespace xpp {
namespace bt {

struct Prepared {
  Bytes checkpoint;
  bool  persistent = false;
  bool  scan       = false;
  bool  published  = false;
};

/// Owned by one torrent. Calls begin on the client loop. Multiple independent
/// ranges can be active concurrently. A returned promise borrows its arguments
/// until settlement or destruction. A worker that survives cancellation must
/// hold its own storage and must stop accessing borrowed memory before return.
/// Keep a promise pending while waiting for capacity. An immediate rejection
/// with xErrno_Again must have zero effects. After any transferred prefix the
/// driver treats rejection as a storage error to avoid replaying the prefix.
class Storage {
public:
  virtual ~Storage()                                                 = default;
  virtual Promise<io::Result<Prepared>> prepare(Metainfo meta, Span<const uint8_t> selection,
                                                bool check_existing) = 0;
  virtual Promise<io::Result<size_t>>   read(FileId file, uint64_t offset, Span<uint8_t> dst) = 0;
  virtual Promise<io::Result<size_t>>   write(FileId file, uint64_t offset,
                                              Span<const uint8_t> src)                        = 0;
  virtual Promise<io::Result<void>>     checkpoint(Bytes) {
    return resolve(io::Result<void>(ok));
  }
  virtual Promise<io::Result<void>> publish() {
    return resolve(io::Result<void>(ok));
  }
  virtual Promise<io::Result<void>> close() {
    return resolve(io::Result<void>(ok));
  }
};

struct AddOptions {
  /// Existing parent directory. The validated torrent name becomes the target.
  PathBuf      directory;
  Own<Storage> storage;
  Mode         mode = Mode::All;
  Vec<FileId>  files;
  Vec<Peer>    peers;
  Vec<String>  trackers;
  Discovery    discovery      = Discovery::Auto;
  bool         upload         = false;
  bool         seed           = false;
  bool         check_existing = false;
};

} // namespace bt
} // namespace xpp

#endif // XPP_BT_STORAGE_H
