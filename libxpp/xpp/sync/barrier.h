/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * barrier.h - xpp::sync::Barrier: reusable barrier with independent
 * participants and explicit retirement.
 *
 * Each participant owns a stable identity backed by shared state. A wait
 * registers only on its first poll and may be withdrawn before release.
 * Once a generation completes, results are retained for cancellation
 * recovery until the matching wait polls or the participant retires.
 */

#ifndef XPP_SYNC_BARRIER_H
#define XPP_SYNC_BARRIER_H

#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/promise/node.h>
#include <xpp/result.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>

namespace xpp {
namespace sync {

/// Error returned by Participant::wait() and Participant::arrive_and_drop().
enum class BarrierError {
  Broken,         ///< A live participant handle was destroyed before release.
  AlreadyWaiting, ///< This identity already has a registered wait.
  PendingResult,  ///< A completed result still has to be collected.
  Inactive,       ///< The handle was moved from or already retired.
};

/// Outcome of one participant's wait in one barrier generation.
struct BarrierWaitResult {
  explicit BarrierWaitResult(bool leader) : m_leader(leader) {}

  /// True for the last participant to arrive in this generation.
  bool is_leader() const noexcept {
    return m_leader;
  }

private:
  bool m_leader;
};

namespace _ {

struct BarrierSlot {
  bool active   = true;
  bool occupied = false;
  // Each live identity must collect its reply before it can arrive again.
  // The barrier can therefore advance at most one phase ahead of this bit.
  bool phase = false;
};

struct BarrierEntry : Waiter {
  explicit BarrierEntry(size_t index) : id(index) {}
  size_t id;
};

struct BarrierState {
  explicit BarrierState(size_t count) : slots(count), live(count) {
    for (size_t i = 0; i < count; ++i)
      slots.push_unchecked(BarrierSlot());
  }

  sys::_::Mutex           mutex;
  Vec<BarrierSlot>        slots;
  WaitQueue<BarrierEntry> arrivals;
  size_t                  live;
  size_t                  registered = 0;
  size_t                  leader     = 0;
  bool                    phase      = false;
  bool                    broken     = false;

  void release(size_t last) {
    registered = 0;
    leader     = last;
    phase      = !phase;
  }

  // New arrivals join behind all outstanding replies. A re-poll or
  // cancellation may unlink any of these entries while the lock is off.
  void wake_released(sys::_::Lock &lock) noexcept {
    while (auto *next = arrivals.front()) {
      if (!broken && slots[next->id].phase == phase) break;
      {
        auto waker = arrivals.wake(*next);
        lock.unlock();
        waker.unwrap().wake();
      }
      lock.lock();
    }
  }
};

using BarrierOutcome = Result<BarrierWaitResult, BarrierError>;

struct BarrierWait : xpp::_::PromiseNode<BarrierOutcome>, BarrierEntry {
  BarrierWait(const Arc<BarrierState> &state, size_t index) : BarrierEntry(index), state(state) {}

  ~BarrierWait() override {
    if (!registered) return;
    Option<PromiseWaker> dropped;
    sys::_::Lock         lock(state->mutex);
    BarrierSlot         &slot = state->slots[id];
    dropped                   = state->arrivals.cancel(*this);
    slot.occupied             = false;
    // Preserve a published reply, including the original leader.
    if (!state->broken && slot.phase == state->phase) --state->registered;
  }

  Option<BarrierOutcome> poll(const PromiseContext &cx) override {
    if (!cx.has_budget()) return none;
    Option<PromiseWaker> dropped;
    sys::_::Lock         lock(state->mutex);
    BarrierSlot         &slot = state->slots[id];
    if (!slot.active || (!registered && slot.occupied)) {
      cx.consume_budget();
      return BarrierOutcome(xpp::err,
                            slot.active ? BarrierError::AlreadyWaiting : BarrierError::Inactive);
    }
    if (slot.phase != state->phase || state->broken) {
      // Normally the releaser already removed this entry. Broken barriers
      // can leave a published reply queued for another participant.
      dropped       = state->arrivals.wake(*this);
      slot.occupied = registered = false;
      cx.consume_budget();
      if (slot.phase == state->phase) return BarrierOutcome(xpp::err, BarrierError::Broken);
      slot.phase = state->phase;
      return BarrierOutcome(xpp::ok, BarrierWaitResult(state->leader == id));
    }
    if (!registered && state->registered + 1 == state->live) {
      state->release(id);
      slot.phase = state->phase;
      cx.consume_budget();
      state->wake_released(lock);
      return BarrierOutcome(xpp::ok, BarrierWaitResult(true));
    }
    dropped = state->arrivals.register_or_update(*this, cx.waker());
    if (!registered) {
      ++state->registered;
      slot.occupied = registered = true;
    }
    return none;
  }

  Arc<BarrierState> state;
  bool              registered = false;
};

} // namespace _

/// Reusable barrier whose participants carry stable independent identities.
class Barrier {
public:
  using WaitResult = BarrierWaitResult;

  /// A move-only participant identity. Destruction of a live handle breaks
  /// the barrier; moving an empty handle does not.
  class Participant {
  public:
    using State = _::BarrierState;

    Participant(const Participant &)            = delete;
    Participant &operator=(const Participant &) = delete;

    Participant(Participant &&other) noexcept
        : m_state(std::move(other.m_state)), m_id(other.m_id) {
      other.m_id = 0;
    }

    /// Transfer the source identity. Replacing a live participant retires
    /// the old identity with the same rules as destroying its handle.
    Participant &operator=(Participant &&other) noexcept {
      if (this != &other) {
        Arc<State>   next_state = std::move(other.m_state);
        const size_t next_id    = other.m_id;
        other.m_id              = 0;
        if (m_state) retire_identity();
        m_state = std::move(next_state);
        m_id    = next_id;
      }
      return *this;
    }

    ~Participant() {
      retire_identity();
    }

    /// Return the wait for this participant. Nothing is registered until
    /// the returned promise is first polled.
    Promise<Result<WaitResult, BarrierError>> wait() & {
      if (!m_state) {
        return resolve(Result<WaitResult, BarrierError>(xpp::err, BarrierError::Inactive));
      }
      return xpp::_::make_pending<_::BarrierOutcome, _::BarrierWait>(nullptr, m_state, m_id);
    }

    /// Contribute this generation's arrival and retire from later ones.
    /// On failure the handle and any existing wait remain untouched.
    Result<void, BarrierError> arrive_and_drop() && {
      if (!m_state) return Result<void, BarrierError>(xpp::err, BarrierError::Inactive);
      sys::_::Lock    lock(m_state->mutex);
      _::BarrierSlot &slot = m_state->slots[m_id];
      if (slot.occupied) return Result<void, BarrierError>(xpp::err, BarrierError::AlreadyWaiting);
      if (slot.phase != m_state->phase)
        return Result<void, BarrierError>(xpp::err, BarrierError::PendingResult);
      if (m_state->broken) return Result<void, BarrierError>(xpp::err, BarrierError::Broken);

      Arc<State> state = std::move(m_state);
      slot.active      = false;
      --state->live;
      if (state->live && state->registered == state->live) {
        state->release(state->arrivals.back()->id);
        state->wake_released(lock);
      }
      lock.unlock();
      return Result<void, BarrierError>(xpp::ok);
    }

  private:
    friend class Barrier;

    Participant(Arc<State> state, size_t id) : m_state(std::move(state)), m_id(id) {}

    void retire_identity() noexcept {
      Arc<State> state = std::move(m_state);
      if (!state) return;
      sys::_::Lock lock(state->mutex);
      if (state->broken) return;
      state->broken     = true;
      state->registered = 0;
      state->wake_released(lock);
    }

    Arc<State> m_state;
    size_t     m_id = 0;
  };

  /// Create COUNT independent participants sharing one barrier state.
  /// Zero participants produces an empty vector.
  static Vec<Participant> participants(size_t count) {
    Arc<_::BarrierState> state = Arc<_::BarrierState>::make(count);
    Vec<Participant>     result(count);
    for (size_t i = 0; i < count; ++i)
      result.push_unchecked(Participant(state, i));
    return result;
  }
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_BARRIER_H
