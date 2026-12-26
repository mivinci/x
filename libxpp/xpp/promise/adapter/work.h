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
#include <xpp/own.h>
#include <xpp/promise/adapter.h>
#include <xpp/promise/allocator.h>
#include <xpp/sys/mutex.h>
#if X_TRACING
#include <xpp/tracing/work_context.h>
#endif

#include <x/base/event.h>

namespace xpp {

namespace _ {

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
    resolver.reject(std::make_exception_ptr(std::runtime_error("xWorkSubmit failed")));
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

  struct Ctx {
    Ctx(PromiseResolver<T> &&r, Func &&fn, const Arc<Handle> &h)
        : resolver(std::move(r)), func(std::move(fn)), handle(h)
#if X_TRACING
          ,
          trace(tracing::_::work_capture() ? tracing::_::work_capture()() : nullptr)
#endif
    {
    }

    PromiseResolver<T> resolver;
    Func               func;
    Arc<Handle>        handle;
#if X_TRACING
    std::unique_ptr<tracing::_::WorkContext> trace;
#endif
  };
  using OwnedCtx = Own<Ctx, PromiseNodeAllocator>;

  static void *run(void *a) {
    auto *ctx = static_cast<Ctx *>(a);
    try {
      return run_catching(ctx);
    } catch (...) {
      // Never let an activation or user exception escape the C worker.
      ctx->resolver.reject(std::current_exception());
      return nullptr;
    }
  }

  static void *run_catching(Ctx *ctx) {
    // Only the submitting loop can cancel a queued xWork. A remote drop
    // still retires the consumer before this worker starts the callable.
    if (!ctx->resolver.is_pending()) return nullptr;
#if X_TRACING
    if (ctx->trace) {
      ctx->trace->invoke(&invoke, ctx);
      return nullptr;
    }
#endif
    invoke(ctx);
    return nullptr;
  }

  static void invoke(void *a) {
    auto *ctx = static_cast<Ctx *>(a);
    invoke_and_resolve(ctx->resolver, ctx->func);
  }

  static void finish(void *a, void *) {
    OwnedCtx ctx(static_cast<Ctx *>(a));
    try {
      return finish_catching(std::move(ctx));
    } catch (...) {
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
