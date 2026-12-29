/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_ENDPOINTS_H
#define XPP_GRPC_ENDPOINTS_H

#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/grpc/status.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/service/balance.h>
#include <xpp/string.h>
#include <xpp/sys/mutex.h>
#include <xpp/vec.h>

#include <x/http/client_pool.h>

namespace xpp {
namespace grpc {

/// Copies share the current HTTP(S) origins and round-robin cursor. A discovery
/// callback can publish a fresh list through any copy, on any thread.
class Endpoints {
  struct Origin {
    String url;

    String operator()() const {
      return url;
    }
  };

  using Snapshot = Option<RoundRobin<Origin>>;
  using Shared   = sys::Mutex<Snapshot>;

public:
  Endpoints() : m_current(Arc<Shared>::make()) {}

  /// Publish the entire list starting at its first origin. An empty list
  /// withdraws all endpoints. An invalid entry preserves the current rotation.
  Result<void> replace(Vec<String> origins) {
    Vec<Origin> validated(origins.len());
    for (auto &origin : origins) {
      auto raw = CString::from_string(origin);
      if (!raw || !xHttpClientValidOrigin(raw->c_str()))
        return err(Status(Code::InvalidArgument, "invalid gRPC endpoint origin"));
      if (origin.ends_with("/")) origin.pop();
      validated.push({std::move(origin)});
    }

    Snapshot next;
    if (!validated.empty()) next = round_robin(std::move(validated));
    // Retire the previous snapshot after releasing the lock.
    std::swap(*m_current->lock(), next);
    return ok;
  }

  /// Return an owned scheme and authority that stays valid across refreshes.
  Result<String> pick() const {
    // Retain the dispatcher under the lock, then select and copy outside it.
    const auto snapshot = *m_current->lock();
    XPP_IF_SOME(dispatch, snapshot) {
      return ok((*dispatch)());
    }
    return err(Status(Code::Unavailable, "no gRPC endpoints"));
  }

  size_t size() const {
    auto current = m_current->lock();
    XPP_IF_SOME(dispatch, *current) {
      return dispatch->size();
    }
    return 0;
  }

private:
  Arc<Shared> m_current;
};

} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_ENDPOINTS_H
