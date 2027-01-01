/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_TYPES_H
#define XPP_BT_TYPES_H

#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/net/addr.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/string.h>

#include <x/bt/bt.h>

namespace xpp {
namespace bt {

using TorrentId = xBtTorrentId;
using FileId    = xBtFileId;
using InfoHash  = xBtInfoHash;
using Stats     = xBtStats;
using Limits    = xBtConfig;

enum class Mode {
  All      = xBtMode_All,
  Selected = xBtMode_Selected,
  OnDemand = xBtMode_OnDemand,
};

enum class Discovery {
  Auto        = xBtDiscovery_Auto,
  TrackerOnly = xBtDiscovery_TrackerOnly,
  Public      = xBtDiscovery_Public,
};

enum class Transport {
  Tcp    = xBtTransport_Tcp,
  Utp    = xBtTransport_Utp,
  WebRtc = xBtTransport_WebRtc,
};

enum class ErrorKind {
  None                 = xBtErrorKind_None,
  InvalidMetainfo      = xBtErrorKind_InvalidMetainfo,
  DuplicateTorrent     = xBtErrorKind_DuplicateTorrent,
  IdentityMismatch     = xBtErrorKind_IdentityMismatch,
  MetadataPending      = xBtErrorKind_MetadataPending,
  NoDiscoverySource    = xBtErrorKind_NoDiscoverySource,
  UnsupportedTransport = xBtErrorKind_UnsupportedTransport,
  InvalidSelection     = xBtErrorKind_InvalidSelection,
  NotSelected          = xBtErrorKind_NotSelected,
  HashesUnavailable    = xBtErrorKind_HashesUnavailable,
  InconsistentHybrid   = xBtErrorKind_InconsistentHybrid,
  Protocol             = xBtErrorKind_Protocol,
  Storage              = xBtErrorKind_Storage,
  Limit                = xBtErrorKind_Limit,
  Paused               = xBtErrorKind_Paused,
  Removed              = xBtErrorKind_Removed,
  Closed               = xBtErrorKind_Closed,
  Cancelled            = xBtErrorKind_Cancelled,
  InvalidState,
  InvalidArgument,
  Busy,
  Network,
  Runtime,
};

struct Error {
  ErrorKind kind;
  xErrno    cause;
  xBtState  stage        = xBtState_FetchingMetadata;
  TorrentId torrent      = 0;
  TorrentId duplicate    = 0;
  xBtConnId conn         = 0;
  FileId    file         = 0;
  int       system_error = 0;
  explicit Error(ErrorKind code, xErrno status = xErrno_InvalidArg) : kind(code), cause(status) {}
  explicit Error(const xBtError &value)
      : kind(static_cast<ErrorKind>(value.kind)), cause(value.cause), stage(value.stage),
        torrent(value.torrent), duplicate(value.duplicate), conn(value.conn), file(value.file),
        system_error(value.system_error) {}
};

template <class T> using Result = xpp::Result<T, Error>;

struct Peer {
  net::SocketAddr address;
  Transport       transport;
  explicit Peer(net::SocketAddr addr, Transport protocol = Transport::Tcp)
      : address(addr), transport(protocol) {}
};

struct ReadOptions {
  uint64_t due_ns = 0;
};

/// A shared, immutable snapshot. Views returned by info() and file() borrow it.
class Metainfo {
public:
  static Result<Metainfo> parse(const Bytes &bytes) {
    xBtMetainfo meta = nullptr;
    auto        rc   = xBtMetainfoParse(bytes.data(), bytes.size(), &meta);
    if (rc) return err(Error(ErrorKind::InvalidMetainfo, rc));
    return ok(adopt(meta));
  }
  static Metainfo adopt(xBtMetainfo handle) {
    return Metainfo(handle);
  }
  Metainfo(const Metainfo &other) : m_native(other.m_native) {
    xBtMetainfoRetain(m_native);
  }
  Metainfo(Metainfo &&other) noexcept : m_native(other.m_native) {
    other.m_native = nullptr;
  }
  Metainfo &operator=(Metainfo other) noexcept {
    std::swap(m_native, other.m_native);
    return *this;
  }
  ~Metainfo() {
    xBtMetainfoRelease(m_native);
  }
  const xBtInfo &info() const & {
    return *xBtMetainfoInfo(m_native);
  }
  const xBtFile *file(FileId id) const & {
    return xBtMetainfoFile(m_native, id);
  }
  xBtMetainfo native_handle() const {
    return m_native;
  }

private:
  explicit Metainfo(xBtMetainfo handle) : m_native(handle) {}
  xBtMetainfo m_native;
};

namespace _ {
inline Error from_status(xErrno rc) {
  switch (rc) {
  case xErrno_AlreadyExists:
    return Error(ErrorKind::DuplicateTorrent, rc);
  case xErrno_NotFound:
    return Error(ErrorKind::Removed, rc);
  case xErrno_Again:
  case xErrno_Busy:
    return Error(ErrorKind::Busy, rc);
  case xErrno_NotSupported:
    return Error(ErrorKind::UnsupportedTransport, rc);
  case xErrno_InvalidState:
    return Error(ErrorKind::InvalidState, rc);
  case xErrno_InvalidArg:
    return Error(ErrorKind::InvalidArgument, rc);
  case xErrno_NoMemory:
    return Error(ErrorKind::Limit, rc);
  default:
    return Error(ErrorKind::Runtime, rc);
  }
}

inline xBtAddress address(net::SocketAddr addr) {
  xBtAddress out = {};
  out.port       = addr.port();
  if (addr.is_ipv4()) {
    out.family = 4;
    std::memcpy(out.ip, addr.as_v4().ip().octets().data, 4);
  } else {
    out.family = 6;
    out.scope  = addr.as_v6().scope_id();
    std::memcpy(out.ip, addr.as_v6().ip().octets().data, 16);
  }
  return out;
}

inline net::SocketAddr address(const xBtAddress &addr) {
  if (addr.family == 4)
    return net::SocketAddr::from(
      net::SocketAddrV4::from(net::Ipv4Addr::from_octets(addr.ip), addr.port));
  uint16_t parts[8];
  for (size_t i = 0; i < 8; ++i)
    parts[i] = static_cast<uint16_t>((addr.ip[i * 2] << 8) | addr.ip[i * 2 + 1]);
  auto ip = net::Ipv6Addr::from(parts[0], parts[1], parts[2], parts[3], parts[4], parts[5],
                                parts[6], parts[7]);
  return net::SocketAddr::from(net::SocketAddrV6::from(ip, addr.port, 0, addr.scope));
}
} // namespace _
} // namespace bt
} // namespace xpp

#endif // XPP_BT_TYPES_H
