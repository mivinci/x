/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_BARRIER_BATCH_H
#define XPP_TRACING_BARRIER_BATCH_H

#include <atomic>
#include <cstddef>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/operation.h>
#include <xpp/sync/once.h>
#include <xpp/tracing/layer.h>
#include <xpp/vec.h>

#include <x/base/trace.h>
#if X_TRACING
#include <x/trace/tracer.h>
#endif

namespace xpp {
namespace tracing {
namespace _ {

struct LayerSet {
  explicit LayerSet(Vec<Layer> &&input) : layers(std::move(input)) {}

  Vec<Layer>        layers;
  double            rate = 1.0;
  std::atomic<bool> closing{false};
};

struct Pending {
  using Result = io::Result<void>;
  using Node   = xpp::_::OwnPromiseNode<Result>;

  explicit Pending(Arc<LayerSet> input) : layers(std::move(input)), native_result(xpp::ok) {
    auto channel = xpp::async<void>();
    ready        = std::move(channel.second);
    ready_node   = xpp::_::_extract_node(std::move(channel.first), "empty ready barrier");
  }

  void remember(Result result) noexcept {
    if (native_result.is_ok() && result.is_err()) native_result = std::move(result);
  }

  Arc<LayerSet>                layers;
  Vec<Node>                    children;
  PromiseResolver<void>        ready;
  xpp::_::OwnPromiseNode<void> ready_node;
  Result                       native_result;
  bool                         close = false;
};

inline io::Result<void> barrier_failure(io::ErrorKind kind) noexcept {
  return io::Result<void>(xpp::err, io::Error(kind));
}

inline void append_barrier(const Arc<Pending> &pending, Barrier barrier) noexcept {
  XPP_TRY {
    Pending::Node node = xpp::_::_extract_node(std::move(barrier), "empty layer barrier");
    if (pending->children.try_push(std::move(node)).is_err())
      pending->remember(barrier_failure(io::ErrorKind::OutOfMemory));
  }
  XPP_CATCH(...) {
    pending->remember(barrier_failure(io::ErrorKind::Other));
  }
}

inline void collect_barriers(const Arc<Pending> &pending, bool runtime) noexcept;

class BarrierBatch {
  struct Shared final {
    explicit Shared(const Arc<Pending> &pending);

    Operation<io::Result<void>>  operation;
    sync::Once<io::Result<void>> once;
  };

  struct CopyResult {
    io::Result<void> operator()(Arc<const io::Result<void>> result) const noexcept {
      return *result;
    }
  };

  struct JoinNode final : xpp::_::PromiseNode<io::Result<void>> {
    explicit JoinNode(Arc<Pending> pending)
        : m_pending(std::move(pending)), m_ready(std::move(m_pending->ready_node)) {}

    Option<io::Result<void>> poll(const PromiseContext &cx) override {
      if (m_ready) {
        if (m_ready->poll(cx).is_none()) return none;
        m_ready.reset();
      }

      bool all_done = true;
      for (size_t i = 0; i < m_pending->children.len(); ++i) {
        Pending::Node &child = m_pending->children[i];
        if (!child) continue;

        Option<io::Result<void>> result;
        XPP_TRY {
          result = child->poll(cx);
        }
        XPP_CATCH(...) {
          m_pending->remember(barrier_failure(io::ErrorKind::Other));
          child.reset();
          continue;
        }
        if (result.is_none()) {
          all_done = false;
          continue;
        }
        m_pending->remember(std::move(result).unwrap());
        child.reset();
      }

      if (!all_done) return none;
      return Option<io::Result<void>>(m_pending->native_result);
    }

  private:
    Arc<Pending>                 m_pending;
    xpp::_::OwnPromiseNode<void> m_ready;
  };

public:
  explicit BarrierBatch(Arc<LayerSet> layers)
      : m_pending(Arc<Pending>::make(std::move(layers))), m_shared(Arc<Shared>::make(m_pending)) {}

  void submit(bool close, xTracer tracer) noexcept {
    const Arc<Pending> pending = m_pending;
    pending->close             = close;
    const bool delayed         = tracer != nullptr;

    collect_barriers(pending, false);

    if (!delayed) {
      finish(pending);
      return;
    }

#if X_TRACING
    Arc<Pending> *callback = new (std::nothrow) Arc<Pending>(pending);
    if (!callback) {
      pending->remember(barrier_failure(io::ErrorKind::OutOfMemory));
      finish(pending);
      return;
    }

    XPP_TRY {
      xTracerFlush(tracer, &BarrierBatch::native_done, callback);
    }
    XPP_CATCH(...) {
      delete callback;
      pending->remember(barrier_failure(io::ErrorKind::Other));
      finish(pending);
    }
#else
    pending->remember(barrier_failure(io::ErrorKind::Other));
    finish(pending);
#endif
  }

  static Barrier wait(const Arc<BarrierBatch> &self) {
    XPP_TRY {
      const Arc<Shared> shared = self->m_shared;
      return shared->once.get_or_init([shared]() { return shared->operation.wait(); })
        .then(CopyResult());
    }
    XPP_CATCH(...) {
      return ready_error(io::ErrorKind::Other);
    }
  }

private:
  static Barrier make_join(const Arc<Pending> &pending) {
    return Barrier(xpp::_::OwnPromiseNode<io::Result<void>>(
      xpp::_::promise::allocate<JoinNode>(nullptr, pending)));
  }

  static void finish(const Arc<Pending> &pending) noexcept {
    if (pending->close) pending->layers->closing.store(true, std::memory_order_release);
    collect_barriers(pending, true);
    pending->ready.resolve();
  }

#if X_TRACING
  static void native_done(void *arg, int error) noexcept {
    Arc<Pending> *callback = static_cast<Arc<Pending> *>(arg);
    if (!callback) return;
    Arc<Pending> pending(*callback);
    delete callback;
    if (error != 0) pending->remember(io::Result<void>(xpp::err, io::Error::from_errno(error)));
    finish(pending);
  }
#endif

  Arc<Pending> m_pending;
  Arc<Shared>  m_shared;
};

inline void collect_barriers(const Arc<Pending> &pending, bool runtime) noexcept {
  for (size_t i = 0; i < pending->layers->layers.len(); ++i) {
    Layer &layer = pending->layers->layers[i];
    if (layer.runtime() != runtime) continue;
    append_barrier(pending, layer.barrier(pending->close));
  }
}

inline BarrierBatch::Shared::Shared(const Arc<Pending> &pending)
    : operation(BarrierBatch::make_join(pending).into_operation()) {}

} // namespace _
} // namespace tracing
} // namespace xpp

#endif
