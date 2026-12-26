/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/adapter/work.h - WorkAdapter for Promise.
 *
 * WorkAdapter<T, Func> bridges thread-pool work (xWorkSubmit) into
 * the Promise system. func() runs on a worker thread; resolve() is
 * called from there (thread-safe via ArcWeak).
 *
 * Used by xpp::work(fn).
 *
 * C++11-compatible. Header-only.
 */
#ifndef XPP_PROMISE_ADAPTER_WORK_H
#define XPP_PROMISE_ADAPTER_WORK_H

#include <exception>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/own.h>
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/error.h>
#include <xpp/sys/mutex.h>
#if X_TRACING
#include <xpp/tracing/work_context.h>
#endif

#include <x/base/event.h>

namespace xpp {

namespace _ {

// Both xpp::work and WorkPool publish results directly from the worker. Their
// cancellation handles and the lifetime of their captures differ.
template <class T, class Func> struct WorkerCall {
  WorkerCall(PromiseResolver<T> &&r, Func &&fn) : resolver(std::move(r)), func(std::move(fn)) {
#if X_TRACING
    if (auto capture = tracing::_::work_capture()) trace = capture();
#endif
  }

  void run() noexcept {
    if (!resolver.is_pending()) return;
    XPP_TRY {
#if X_TRACING
      if (trace) return trace->invoke(&invoke, this);
#endif
      invoke(this);
    }
    XPP_CATCH(...) {
      reject(current_failure());
    }
  }

  void reject(Failure error) noexcept {
    XPP_TRY {
      resolver.reject(std::move(error));
    }
    XPP_CATCH(...) {
      // The result was published before waking the consumer. A throwing
      // wake callback must not unwind through the C worker or stop loop.
    }
  }

  PromiseResolver<T> resolver;
  Func               func;
#if X_TRACING
  Own<tracing::_::WorkContext> trace;
#endif

private:
  static void invoke(void *arg) {
    auto *call = static_cast<WorkerCall *>(arg);
    invoke_and_resolve(call->resolver, call->func);
  }
};

/* ── WorkAdapter<T, Func> ────────────────────────────────────────── */

/**
 * Runs `fn` on the thread pool and resolves the promise with its result.
 *
 * The loop owns Ctx after submission. The adapter can die before either
 * callback, or outlive the loop itself. Share just the cancellation handle
 * so completion can release the function's captures in either order.
 */
template <class T, class Func> class WorkAdapter {
  static void reject_submission(PromiseResolver<T> &resolver) {
    resolver.reject(submission_failure("xWorkSubmit failed"));
  }

public:
  WorkAdapter(PromiseResolver<T> &&r, Func &&fn,
              void (*on_failure)(PromiseResolver<T> &) = reject_submission)
      : m_handle(Arc<Handle>::make(nullptr)) {
    // Func can require extended alignment even in C++11.
    OwnedCtx ctx(promise::allocate<Ctx>(nullptr, std::move(r), std::move(fn), m_handle));
    {
      auto work = m_handle->lock();
      *work     = xWorkSubmit(nullptr, &run, &finish, &finish, ctx.get());
      if (*work) {
        ctx.release();
        return;
      }
    }
    on_failure(ctx->resolver);
  }

  ~WorkAdapter() {
    // Keep the slot from being recycled between checking it and cancelling.
    auto work = m_handle->lock();
    if (*work) xWorkCancel(*work);
  }

  WorkAdapter(const WorkAdapter &)            = delete;
  WorkAdapter &operator=(const WorkAdapter &) = delete;
  WorkAdapter(WorkAdapter &&)                 = delete;
  WorkAdapter &operator=(WorkAdapter &&)      = delete;

private:
  using Handle = sys::Mutex<xWork>;

  struct Ctx : WorkerCall<T, Func> {
    Ctx(PromiseResolver<T> &&r, Func &&fn, const Arc<Handle> &h)
        : WorkerCall<T, Func>(std::move(r), std::move(fn)), handle(h) {}

    Arc<Handle> handle;
  };
  using OwnedCtx = Own<Ctx, PromiseNodeAllocator>;

  static void *run(void *a) {
    static_cast<Ctx *>(a)->run();
    return nullptr;
  }

  static void finish(void *a, void *) {
    OwnedCtx ctx(static_cast<Ctx *>(a));
    XPP_TRY {
      return finish_catching(std::move(ctx));
    }
    XPP_CATCH(...) {
      // Completion cannot report an error, but must retire its callback.
    }
  }

  static void finish_catching(OwnedCtx ctx) {
#if X_TRACING
    auto trace = std::move(ctx->trace);
    if (trace) {
      trace->invoke(&cleanup, ctx.release());
      return;
    }
#endif
    cleanup(ctx.release());
  }

  static void cleanup(void *a) {
    OwnedCtx ctx(static_cast<Ctx *>(a));
    *ctx->handle->lock() = nullptr;
  }

  Arc<Handle> m_handle;
};

} // namespace _

} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_WORK_H
