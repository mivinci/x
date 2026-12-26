/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_SESSION_H
#define XPP_QUIC_SESSION_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/promise/context.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/stream.h>
#include <xpp/scheduler.h>

#include <x/base/error.h>
#include <x/base/list.h>
#include <x/quic/quic.h>

namespace xpp {
namespace quic {
namespace _ {

// Items the loop has accepted for a remote next(). Accepting removes an item
// from C, so it waits here if that next() is cancelled. Holds at most one.
template <class Item> struct Intake : WaitSlot {
  using Entry = Item;

  // Again if there is neither an item nor a terminal status.
  xErrno take(Option<Ref<Item>> &out) {
    if (ready) {
      out = ready.take();
      return xErrno_Ok;
    }
    auto result = status;
    status      = xErrno_Again;
    return result;
  }

  // The owner knows what its items share.
  template <class Owner> xErrno accept(Owner &owner, xQuicDirection dir, Option<Ref<Item>> &out) {
    if (ready) return take(out);
    typename Item::Handle raw    = nullptr;
    auto                  result = owner.next(dir, &raw);
    if (!result) out = owner.wrap(raw);
    return result;
  }

  template <class Owner>
  Option<PromiseWaker> advance(Owner &owner, xQuicDirection dir, unsigned events) {
    if (!active) return none;
    if (!remote || owner.dead()) {
      if (!(events & (xQuicEvent_Readable | xQuicEvent_Closed))) return none;
      return waker.take();
    }
    if (!ready && status == xErrno_Again) {
      XPP_TRY {
        status = accept(owner, dir, ready);
      }
      XPP_CATCH(...) {
        status = xErrno_NoMemory;
      }
      if (status == xErrno_Again) return none;
      if (!status) status = xErrno_Again;
    }
    return waker.take();
  }

  Option<Ref<Item>> ready;
  xErrno            status = xErrno_Again;
};

struct OpenRequest : Request {
  explicit OpenRequest(xQuicDirection direction) : direction(direction) {}

  xQuicDirection           direction;
  Option<Ref<StreamState>> stream;
};

struct Session final : Resident<Session, xQuicConn> {
  explicit Session(size_t staging_limit) : staging(Arc<Staging>::make(staging_limit)) {
    xListInit(&opening);
  }

  static void observe(xQuicConn conn, xQuicNotifyFunc fn, void *arg) {
    xQuicConnSetNotify(conn, fn, arg);
  }
  static void destroy(xQuicConn conn) {
    xQuicConnDestroy(conn);
  }

  void opened() {
    snapshot();
  }
  bool finished() const {
    auto status = xQuicConnStatus(handle);
    return status && status != xErrno_Again;
  }

  // Release unclaimed streams on the loop which owns them.
  void abandon() {
    Option<Ref<StreamState>> unclaimed[4];
    Lock                     lock(gate);
    for (int dir = 0; dir < 2; ++dir) {
      unclaimed[dir]     = std::move(spare[dir]);
      unclaimed[dir + 2] = std::move(incoming[dir].ready);
    }
    lock.unlock();
    for (auto &stream : unclaimed) {
      while (stream)
        stream = std::move(stream.as_deref()->state->spare);
    }
  }

  // Everything below needs the gate, except where noted.

  // Publish the state other threads see. Closed is always followed by a
  // notification, so a snapshot can lag behind C but never misses an end.
  void snapshot() {
    if (status && status != xErrno_Again) return;
    if (!alpn[0]) {
      auto *name = xQuicConnAlpn(handle);
      if (name) std::strncpy(alpn, name, sizeof(alpn) - 1);
    }
    auto current = xQuicConnStatus(handle);
    if (current == xErrno_InvalidContext) return;
    if (current && current != xErrno_Again) reason = xQuicConnError(handle);
    status = current;
  }

  void commands(Lock &) {
    if (!closing) return;
    closing = false;
    Binding binding(loop);
    xQuicConnClose(handle, close_code, close_reason);
  }

  void serve(Lock &lock, unsigned events) {
    if (!dead()) commands(lock);
    if (!events || (events & (xQuicEvent_Connected | xQuicEvent_Closed))) snapshot();
    Option<PromiseWaker> woken[3];
    if (events & (xQuicEvent_Connected | xQuicEvent_Closed)) woken[0] = connecting.waker.take();
    for (auto dir : {xQuicDirection_Bidi, xQuicDirection_Uni})
      woken[dir + 1] = incoming[dir].advance(*this, dir, events);
    xList settled;
    xListInit(&settled);
    advance_opening(settled, events);
    lock.unlock();
    for (auto &waker : woken)
      notify(waker.take());
    lock.lock();
    wake_all(lock, settled);
  }

  void advance_opening(xList &settled, unsigned events) {
    bool   blocked[2] = {};
    xList *item, *next;
    xListForEachSafe(item, next, &opening) {
      auto &request = *static_cast<OpenRequest *>(static_cast<Request *>(item));
      auto  dir     = request.direction;
      if (request.remote && !dead()) {
        if (blocked[dir]) continue;
        XPP_TRY {
          request.status = open(dir, request.stream);
        }
        XPP_CATCH(...) {
          request.status = xErrno_NoMemory;
        }
        if (request.status == xErrno_Again) {
          blocked[dir] = true;
          continue;
        }
        request.done = true;
      } else if (!(events & (xQuicEvent_Writable | xQuicEvent_Closed)) && !spare[dir]) {
        continue;
      }
      xListDel(item);
      xListAddTail(&settled, item);
    }
  }

  Ref<StreamState> wrap(xQuicStream raw) {
    return adopt<StreamState>(raw, staging);
  }

  xErrno next(xQuicDirection dir, xQuicStream *out) {
    return xQuicConnAccept(handle, dir, out);
  }

  xErrno open(xQuicDirection dir, Option<Ref<StreamState>> &out) {
    auto current = xQuicConnStatus(handle);
    if (current) return current;
    if (spare[dir]) {
      out        = spare[dir].take();
      spare[dir] = std::move(out.as_deref()->state->spare);
      return xErrno_Ok;
    }
    xQuicStream raw = nullptr;
    current         = xQuicConnOpen(handle, dir, &raw);
    if (!current) out = wrap(raw);
    return current;
  }

  // An open stream already used the peer's credit. Keep it for the next
  // open() instead of showing the peer an empty stream.
  void recycle(xQuicDirection dir, Option<Ref<StreamState>> &stream) {
    if (dead()) return;
    stream.as_deref()->state->spare = std::move(spare[dir]);
    spare[dir]                      = stream.take();
    if (!xListEmpty(&opening)) post();
  }

  // The rest takes the gate itself.

  Error error_of(xErrno fallback) {
    Lock lock(gate);
    auto detail = handle && owner->is_owner() ? xQuicConnError(handle) : reason;
    if (detail.status) return detail;
    if (fallback) return error(fallback);
    return dead() ? error(xErrno_Cancelled) : detail;
  }

  Option<Error> terminal(const PromiseContext &cx, xErrno result) {
    if (result == xErrno_Cancelled) return cx.cancel();
    auto why = error_of(result);
    if (why.kind == xQuicError_Application && !why.code) return none;
    return why;
  }

  size_t buffered() {
    Lock lock(gate);
    return handle ? xQuicConnBuffered(handle) : 0;
  }

  xErrno close(uint64_t code, const char *text) {
    Lock lock(gate);
    if (!handle) return xErrno_Cancelled;
    if (owner->is_owner()) {
      commands(lock);
      return xQuicConnClose(handle, code, text);
    }
    if (code > kMaxCode) return xErrno_InvalidArg;
    if (closed || (status && status != xErrno_Again)) return xErrno_Ok;
    if (dead()) return xErrno_Cancelled;
    size_t len = text ? std::strlen(text) : 0;
    if (len >= sizeof(close_reason)) return xErrno_InvalidArg;
    if (len) std::memcpy(close_reason, text, len);
    close_code = code;
    closing = closed = true;
    post();
    return xErrno_Ok;
  }

  const Arc<Staging>       staging;
  WaitSlot                 connecting;
  Intake<StreamState>      incoming[2];
  xList                    opening;
  Option<Ref<StreamState>> spare[2];
  xErrno                   status    = xErrno_Again;
  char                     alpn[256] = {}; // Fixed once connected.

private:
  Error    reason            = {};
  bool     closing           = false;
  bool     closed            = false;
  uint64_t close_code        = 0;
  char     close_reason[256] = {};
};

} // namespace _
} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_SESSION_H
