/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_JOB_H
#define XPP_BT_JOB_H

#include <algorithm>
#include <cstdint>
#include <utility>

#include <xpp/bt/storage.h>
#include <xpp/bt/transport.h>
#include <xpp/http/client.h>
#include <xpp/http/response.h>
#include <xpp/http/status.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>
#include <xpp/net/dns.h>
#include <xpp/task/work_pool.h>

namespace xpp {
namespace bt {
namespace _ {

struct JobRef {
  explicit JobRef(xBtJob job) : handle(job) {}
  JobRef(const JobRef &)            = delete;
  JobRef &operator=(const JobRef &) = delete;
  ~JobRef() {
    xBtJobRelease(handle);
  }
  xBtJob handle;
};

struct Outcome {
  xBtJobResult    value = {};
  Bytes           bytes;
  Vec<xBtAddress> addresses;
  Own<Pipe>       pipe;

  explicit Outcome(xErrno status = xErrno_Ok) {
    value.status = status;
  }
  explicit Outcome(io::Error error) {
    value.status = error.raw_xerrno();
    if (value.status == xErrno_Ok) value.status = xErrno_SysError;
    value.system_error = error.raw_os_error();
    if (error.kind() == io::ErrorKind::NotFound || error.kind() == io::ErrorKind::UnexpectedEof)
      value.status = xErrno_NotFound;
  }
  const xBtJobResult *result() {
    value.data          = bytes.data();
    value.len           = bytes.size();
    value.addresses     = addresses.data();
    value.address_count = addresses.len();
    return &value;
  }
};

/// The job lease outlives each borrowed segment, including a cancelled disk
/// operation. Short transfers are continued only after the previous poll ends.
class Transfer : public xpp::_::PromiseNode<Outcome> {
public:
  Transfer(Storage &store, Arc<JobRef> job) : m_store(store), m_job(std::move(job)) {}
  Option<Outcome> poll(const PromiseContext &cx) override {
    const auto &info = *xBtJobGetInfo(m_job->handle);
    while (m_done < info.len) {
      if (!cx.has_budget()) return none;
      size_t left = info.len - m_done;
      if (!m_op) {
        auto offset = info.offset + m_done;
        auto op =
          info.dst ? m_store.read(info.file, offset, Span<uint8_t>(info.dst + m_done, left))
                   : m_store.write(info.file, offset, Span<const uint8_t>(info.src + m_done, left));
        m_op = xpp::_::_extract_node(std::move(op), "empty storage transfer");
      }
      auto before   = cx.remaining_budget();
      auto received = m_op->poll(cx);
      if (!received) return none;
      m_op.reset();
      cx.completed(before);
      auto &count = received.unwrap();
      if (!count) {
        auto result = Outcome(count.unwrap_err());
        // Again promises that no bytes were transferred. After a short
        // write, a rejection belongs to this transfer, not a new job.
        if (m_done && result.value.status == xErrno_Again) result.value.status = xErrno_SysError;
        return result;
      }
      if (*count > left) return Outcome(xErrno_InvalidArg);
      if (!*count) return Outcome(info.dst ? xErrno_NotFound : xErrno_SysError);
      m_done += *count;
    }
    return Outcome();
  }

private:
  Storage                                   &m_store;
  Arc<JobRef>                                m_job;
  size_t                                     m_done = 0;
  xpp::_::OwnPromiseNode<io::Result<size_t>> m_op;
};

inline Promise<Outcome> store_job(Storage &storage, const Arc<JobRef> &job) {
  const xBtJobInfo         &info = *xBtJobGetInfo(job->handle);
  Promise<io::Result<void>> op;
  switch (info.kind) {
  case xBtJobKind_PrepareStore: {
    xBtMetainfoRetain(info.metainfo);
    auto                meta = Metainfo::adopt(info.metainfo);
    Span<const uint8_t> selection(info.selected, meta.info().file_count);
    return storage.prepare(std::move(meta), selection, info.check_existing)
      .then([](io::Result<Prepared> prepared) {
        if (!prepared) return Outcome(prepared.unwrap_err());
        Outcome out;
        out.value.scan       = prepared->scan;
        out.value.published  = prepared->published;
        out.value.persistent = prepared->persistent;
        out.bytes            = std::move(prepared->checkpoint);
        return out;
      });
  }
  case xBtJobKind_StoreRead:
  case xBtJobKind_StoreWrite:
    return xpp::_::make_pending<Outcome, Transfer>(nullptr, storage, job);
  case xBtJobKind_Checkpoint:
    op = storage.checkpoint(Bytes::from(info.src, info.len));
    break;
  case xBtJobKind_Publish:
    op = storage.publish();
    break;
  case xBtJobKind_CloseStore:
    op = storage.close();
    break;
  default:
    return resolve(Outcome(xErrno_NotSupported));
  }
  return op.then(
    [](io::Result<void> status) { return status ? Outcome() : Outcome(status.unwrap_err()); });
}

inline Promise<Outcome> announce(http::Client &client, const char *url) {
  return client.get(url).then([](http::Result<http::Response> response) -> Promise<Outcome> {
    if (!response || !http::is_success(response->status()))
      return resolve(Outcome(xErrno_SysError));
    auto body = Arc<io::Take<http::Body>>::make(response->into_body(), 1024u * 1024u + 1);
    return io::read_all(*body).then([body](io::Result<Vec<uint8_t>> data) {
      if (!data) return Outcome(data.unwrap_err());
      if (!body->remaining()) return Outcome(xErrno_Busy);
      Outcome out;
      out.bytes = Bytes::from(std::move(*data));
      return out;
    });
  });
}

inline Promise<Outcome> network_job(const xBtJobInfo &info, http::Client &client,
                                    Adapters &adapters) {
  switch (info.kind) {
  case xBtJobKind_Resolve:
    return net::lookup_host(info.name).then([](io::Result<Vec<net::SocketAddr>> addresses) {
      if (!addresses) return Outcome(addresses.unwrap_err());
      Outcome out;
      for (const auto &addr : *addresses) {
        out.addresses.push(address(addr));
        if (out.addresses.len() == 32) break;
      }
      return out;
    });
  case xBtJobKind_Connect: {
    auto addr = address(info.peer.address);
    if (info.peer.transport == xBtTransport_Utp && adapters.utp) {
      return adapters.utp->connect(addr).then([](io::Result<Own<Pipe>> result) {
        if (!result) return Outcome(result.unwrap_err());
        Outcome out;
        out.pipe = std::move(*result);
        return out;
      });
    }
    if (info.peer.transport != xBtTransport_Tcp) return resolve(Outcome(xErrno_NotSupported));
    return net::TcpStream::connect(addr).then([](io::Result<net::TcpStream> result) {
      if (!result) return Outcome(result.unwrap_err());
      Outcome out;
      out.pipe = Own<Pipe>(new TcpPipe(std::move(*result)));
      return out;
    });
  }
  case xBtJobKind_HttpAnnounce:
    return announce(client, info.name);
  case xBtJobKind_WebSocketAnnounce:
    if (adapters.webtorrent) {
      return adapters.webtorrent->announce(info).then([](io::Result<uint32_t> interval) {
        if (!interval) return Outcome(interval.unwrap_err());
        Outcome out;
        out.value.interval = *interval;
        return out;
      });
    }
    break;
  }
  return resolve(Outcome(xErrno_NotSupported));
}

inline uint64_t delay_ms(uint64_t now, uint64_t deadline) {
  if (deadline <= now) return 0;
  uint64_t ns = deadline - now;
  return ns / 1000000 + (ns % 1000000 != 0);
}

struct Job {
  explicit Job(xBtJob value) : native(Arc<JobRef>::make(value)) {}
  const xBtJobInfo &info() const {
    return *xBtJobGetInfo(native->handle);
  }

  void start(uint64_t now, WorkPool &pool, Storage &store, http::Client &client,
             Adapters &adapters) {
    if (info().kind <= xBtJobKind_WebSocketAnnounce) {
      auto op = network_job(info(), client, adapters);
      pending.start(
        timeout(delay_ms(now, info().deadline_ns), std::move(op)).then([](Option<Outcome> out) {
          if (!out) return Outcome(xErrno_Timeout);
          return std::move(out).unwrap();
        }));
    } else if (info().kind <= xBtJobKind_HashPiece) {
      auto ref = native;
      pending.start(pool.submit([ref] { return Outcome(xBtJobExecute(ref->handle)); }));
    } else {
      pending.start(store_job(store, native));
    }
  }

  Option<Outcome> poll(const PromiseContext &cx) {
    if (cancelled && info().kind <= xBtJobKind_WebSocketAnnounce) {
      pending.reset();
      return Outcome(xErrno_Cancelled);
    }
    auto result = pending.poll(cx);
    if (!result) return none;
    auto &value = result.unwrap();
    if (!value) {
      auto failure = value.unwrap_err();
      if (failure == AsyncError::WorkPoolFull) return Outcome(xErrno_Again);
      return Outcome(failure == AsyncError::Cancelled ? xErrno_Cancelled : xErrno_SysError);
    }
    return std::move(*value);
  }

  Arc<JobRef>      native;
  bool             cancelled = false;
  Pending<Outcome> pending;
};

// Keep a slow tracker, a disk backlog and a full hash pool from occupying
// one another's slots. Tiny sessions can still run every class serially.
class JobCapacity {
public:
  JobCapacity(uint32_t limit, size_t workers) {
    m_network = std::max(1u, limit / 2);
    m_hash    = std::max(1u, std::min(limit / 4, static_cast<uint32_t>(2 * workers)));
    m_storage = limit > m_network + m_hash ? limit - m_network - m_hash : 1;
  }
  uint32_t ready() const {
    uint32_t mask = 0;
    if (m_network) mask |= kNetwork;
    if (m_hash) mask |= kHash;
    if (m_storage) mask |= ~(kNetwork | kHash);
    return mask;
  }
  uint32_t &slots(xBtJobKind kind) {
    if (XBT_JOB(kind) & kNetwork) return m_network;
    if (XBT_JOB(kind) & kHash) return m_hash;
    return m_storage;
  }

private:
  static constexpr uint32_t kNetwork = XBT_JOB(xBtJobKind_Resolve) | XBT_JOB(xBtJobKind_Connect) |
                                       XBT_JOB(xBtJobKind_HttpAnnounce) |
                                       XBT_JOB(xBtJobKind_WebSocketAnnounce);
  static constexpr uint32_t kHash = XBT_JOB(xBtJobKind_VerifyMetadata) |
                                    XBT_JOB(xBtJobKind_VerifyHashes) |
                                    XBT_JOB(xBtJobKind_HashPiece);
  uint32_t m_network, m_hash, m_storage;
};

} // namespace _
} // namespace bt
} // namespace xpp
#endif // XPP_BT_JOB_H
