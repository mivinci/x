/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_adapter_work.h - WorkAdapter for Promise.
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
#include <mutex>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise_adapter.h>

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
public:
  WorkAdapter(PromiseResolver<T> &&r, Func &&fn) : m_handle(Arc<Handle>::make()) {
    auto                       *ctx = new Ctx{std::move(r), std::move(fn), m_handle};
    std::lock_guard<std::mutex> lock(m_handle->mutex);
    m_handle->work = xWorkSubmit(nullptr, &run, &finish, &finish, ctx);
    if (!m_handle->work) {
      ctx->resolver.reject(std::make_exception_ptr(std::runtime_error("xWorkSubmit failed")));
      delete ctx;
    }
  }

  ~WorkAdapter() {
    // Keep the slot from being recycled between checking it and cancelling.
    std::lock_guard<std::mutex> lock(m_handle->mutex);
    if (m_handle->work) xWorkCancel(m_handle->work);
  }

  WorkAdapter(const WorkAdapter &)            = delete;
  WorkAdapter &operator=(const WorkAdapter &) = delete;
  WorkAdapter(WorkAdapter &&)                 = delete;
  WorkAdapter &operator=(WorkAdapter &&)      = delete;

private:
  struct Handle {
    std::mutex mutex;
    xWork      work = nullptr;
  };

  struct Ctx {
    PromiseResolver<T> resolver;
    Func               func;
    Arc<Handle>        handle;
  };

  static void *run(void *a) {
    auto *ctx = static_cast<Ctx *>(a);
    try {
      invoke_and_resolve(ctx->resolver, ctx->func);
    } catch (...) {
      // Never let a user exception escape through the C thread entry point.
      ctx->resolver.reject(std::current_exception());
    }
    return nullptr;
  }
  static void finish(void *a, void *) {
    auto *ctx = static_cast<Ctx *>(a);
    {
      std::lock_guard<std::mutex> lock(ctx->handle->mutex);
      ctx->handle->work = nullptr;
    }
    delete ctx;
  }

  Arc<Handle> m_handle;
};

} // namespace _

} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_WORK_H
