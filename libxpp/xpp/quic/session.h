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

// Both endpoints and sessions accept a native handle in one direction.
struct StreamInput {
  static constexpr unsigned kReadable = xQuicEvent_Readable;

  StreamInput(xQuicDirection direction) : direction(direction) {}
  xQuicDirection direction;

  template <class Owner> auto queue(Owner &owner) const -> decltype((owner.incoming[direction])) {
    return owner.incoming[direction];
  }

  template <class Owner, class Item> xErrno read(Owner &owner, Option<Ref<Item>> &out) const {
    typename Item::Handle raw    = nullptr;
    auto                  result = owner.next(direction, &raw);
    if (!result) out = owner.wrap(raw);
    return result;
  }
};

// Items the loop has accepted for a remote next(). Accepting removes an item
// from C, so it waits here if that next() is cancelled. Holds at most one.
template <class Item, class Input> struct IntakeQueue : WaitSlot {
  using Entry = Item;

  // Again if there is neither an item nor a terminal status.
  xErrno take(Option<Item> &out) {
    if (ready) {
      out = ready.take();
      return xErrno_Ok;
    }
    auto result = status;
    status      = xErrno_Again;
    return result;
  }

  template <class Owner> xErrno accept(Owner &owner, Input input, Option<Item> &out) {
    if (ready || status != xErrno_Again) return take(out);
    return input.read(owner, out);
  }

  template <class Owner> Option<PromiseWaker> advance(Owner &owner, Input input, unsigned events) {
    if (!active) return none;
    if (!remote || owner.dead()) {
      if (!(events & (Input::kReadable | xQuicEvent_Closed))) return none;
      return waker.take();
    }
    if (!ready && status == xErrno_Again) {
      XPP_TRY {
        status = input.read(owner, ready);
      }
      XPP_CATCH(...) {
        status = xErrno_NoMemory;
      }
      if (status == xErrno_Again) return none;
      if (!status) status = xErrno_Again;
    }
    return waker.take();
  }

  Option<Item> ready;
  xErrno       status = xErrno_Again;
};

template <class Item> using Intake = IntakeQueue<Ref<Item>, StreamInput>;

struct OpenRequest : Request {
  explicit OpenRequest(xQuicDirection direction) : direction(direction) {}

  xQuicDirection           direction;
  Option<Ref<StreamState>> stream;
};

// The two transports have the same stream handles, credit and cancellation
// rules. Each supplies its own session calls and terminal snapshot.
template <class Self, class H> struct StreamSession : Resident<Self, H> {
  using Resident<Self, H>::dead;
  using Resident<Self, H>::gate;
  using Resident<Self, H>::handle;
  using Resident<Self, H>::owner;

  explicit StreamSession(size_t staging_limit) : staging(Arc<Staging>::make(staging_limit)) {
    xListInit(&opening);
  }

  void opened() {
    static_cast<Self &>(*this).snapshot();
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

  void serve_streams(Lock &lock, unsigned events) {
    Option<PromiseWaker> woken[3];
    if (events & (xQuicEvent_Connected | xQuicEvent_Closed)) woken[0] = connecting.waker.take();
    for (auto dir : {xQuicDirection_Bidi, xQuicDirection_Uni})
      woken[dir + 1] = incoming[dir].advance(static_cast<Self &>(*this), dir, events);
    xList settled;
    xListInit(&settled);
    advance_opening(settled, events);
    lock.unlock();
    for (auto &waker : woken)
      notify(waker.take());
    lock.lock();
    this->wake_all(lock, settled);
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

  xErrno open(xQuicDirection dir, Option<Ref<StreamState>> &out) {
    auto &session = static_cast<Self &>(*this);
    auto  current = session.current_status();
    if (current) return current;
    if (spare[dir]) {
      out        = spare[dir].take();
      spare[dir] = std::move(out.as_deref()->state->spare);
      return xErrno_Ok;
    }
    xQuicStream raw = nullptr;
    current         = session.open_stream(dir, &raw);
    if (!current) out = wrap(raw);
    return current;
  }

  // An open stream already used the peer's credit. Keep it for the next
  // open() instead of showing the peer an empty stream.
  void cancel_open(Lock &, xQuicDirection dir, Option<Ref<StreamState>> &stream) {
    if (dead()) return;
    stream.as_deref()->state->spare = std::move(spare[dir]);
    spare[dir]                      = stream.take();
    if (!xListEmpty(&opening)) this->post();
  }

  // The rest takes the gate itself.

  Error error_of(xErrno fallback) {
    Lock lock(gate);
    if (reason.status) return reason;
    if (handle && owner->is_owner()) {
      Binding binding(this->loop);
      auto    detail = Self::detail(handle);
      if (detail.status) return detail;
    }
    if (fallback) return error(fallback);
    return dead() ? error(xErrno_Cancelled) : reason;
  }

  Option<Error> terminal(const PromiseContext &cx, xErrno result) {
    if (result == xErrno_Cancelled) return cx.cancel();
    auto why = error_of(result);
    if (why.kind == xQuicError_Application && !why.code) return none;
    return why;
  }

  const Arc<Staging>       staging;
  WaitSlot                 connecting;
  Intake<StreamState>      incoming[2];
  xList                    opening;
  Option<Ref<StreamState>> spare[2];
  xErrno                   status = xErrno_Again;
  Error                    reason = {};
};

struct Session final : StreamSession<Session, xQuicConn> {
  explicit Session(size_t staging_limit) : StreamSession(staging_limit) {}

  static void observe(xQuicConn conn, xQuicNotifyFunc fn, void *arg) {
    xQuicConnSetNotify(conn, fn, arg);
  }
  static void destroy(xQuicConn conn) {
    xQuicConnDestroy(conn);
  }
  static Error detail(xQuicConn conn) {
    return xQuicConnError(conn);
  }
  xErrno current_status() const {
    return xQuicConnStatus(handle);
  }
  bool finished() const {
    auto current = current_status();
    return current && current != xErrno_Again;
  }
  xErrno next(xQuicDirection dir, xQuicStream *out) {
    return xQuicConnAccept(handle, dir, out);
  }
  xErrno open_stream(xQuicDirection dir, xQuicStream *out) {
    return xQuicConnOpen(handle, dir, out);
  }

  // Publish the state other threads see. Closed is always followed by a
  // notification, so a snapshot can lag behind C but never misses an end.
  void snapshot() {
    if (status && status != xErrno_Again) return;
    if (!alpn[0]) {
      auto *name = xQuicConnAlpn(handle);
      if (name) std::strncpy(alpn, name, sizeof(alpn) - 1);
    }
    auto current = current_status();
    if (current == xErrno_InvalidContext) return;
    if (current && current != xErrno_Again) reason = detail(handle);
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
    serve_streams(lock, events);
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

  char alpn[256] = {}; // Fixed once connected.

private:
  bool     closing           = false;
  bool     closed            = false;
  uint64_t close_code        = 0;
  char     close_reason[256] = {};
};

} // namespace _
} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_SESSION_H
