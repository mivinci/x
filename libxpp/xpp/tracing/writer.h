/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TRACING_WRITER_H
#define XPP_TRACING_WRITER_H

#include <cerrno>
#include <cstddef>
#include <new>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/tracing/layer.h>

#include <x/log/writer.h>

namespace xpp {
namespace tracing {
namespace _ {

/// Move-only RAII adapter over the C asynchronous writer. The C writer owns
/// its consumer thread and options/path copies, so this wrapper only keeps
/// the handle alive and bridges flush/close barriers to xpp promises.
class Writer {
public:
  Writer() noexcept : m_writer(nullptr) {}

  Writer(const Writer &)            = delete;
  Writer &operator=(const Writer &) = delete;

  Writer(Writer &&other) noexcept : m_writer(other.m_writer) {
    other.m_writer = nullptr;
  }

  Writer &operator=(Writer &&other) noexcept {
    if (this != &other) {
      if (m_writer) xLogWriterDestroy(m_writer);
      m_writer       = other.m_writer;
      other.m_writer = nullptr;
    }
    return *this;
  }

  ~Writer() {
    if (m_writer) xLogWriterDestroy(m_writer);
  }

  io::Result<void> open(const xLogWriterOptions &options) {
    if (m_writer) return io::Result<void>(xpp::err, io::Error(io::ErrorKind::AlreadyExists));

    xLogWriter fresh = nullptr;
    const int  error = xLogWriterOpen(&options, &fresh);
    if (error != 0) {
      if (fresh) xLogWriterDestroy(fresh);
      const int code = error > 0 ? error : EIO;
      return io::Result<void>(xpp::err, io::Error::from_errno(code));
    }
    if (!fresh) return io::Result<void>(xpp::err, io::Error::from_errno(EIO));
    m_writer = fresh;
    return io::Result<void>(xpp::ok);
  }

  /// Always consumes payload, calling drop exactly once when rejected.
  bool push(bool priority, size_t size_bytes, void *payload, xLogEncodeFunc encode,
            xLogDropFunc drop) {
    if (!m_writer) {
      if (drop) drop(payload);
      return false;
    }
    return xLogWriterPush(m_writer, priority, size_bytes, payload, encode, drop);
  }

  /// Publish a flush barrier immediately; never requires an event loop.
  Promise<io::Result<void>> flush() {
    return publish_barrier(false);
  }

  /// Stop admission and publish a close barrier immediately.
  Promise<io::Result<void>> close() {
    return publish_barrier(true);
  }

  Stats stats() const {
    const xLogWriterStats raw = xLogWriterGetStats(m_writer);
    Stats                 result;
    result.accepted        = raw.accepted;
    result.dropped         = raw.dropped;
    result.errors          = raw.errors;
    result.pending_records = raw.pending_records;
    result.pending_bytes   = raw.pending_bytes;
    return result;
  }

private:
  struct BarrierState {
    explicit BarrierState(PromiseResolver<io::Result<void>> &&resolver_)
        : resolver(std::move(resolver_)) {}

    PromiseResolver<io::Result<void>> resolver;
  };

  static void barrier_callback(void *context, int error) noexcept {
    XPP_TRY {
      struct Release {
        explicit Release(BarrierState *state_) noexcept : state(state_) {}
        ~Release() {
          delete state;
        }
        Release(const Release &)            = delete;
        Release &operator=(const Release &) = delete;

        BarrierState *state;
      };

      PromiseResolver<io::Result<void>> resolver;
      {
        Release release(static_cast<BarrierState *>(context));
        resolver = std::move(release.state->resolver);
      }
      io::Result<void> result =
        error == 0 ? io::Result<void>(xpp::ok)
                   : io::Result<void>(xpp::err, io::Error::from_errno(error > 0 ? error : EIO));
      resolver.resolve(std::move(result));
    }
    XPP_CATCH(...) {}
  }

  Promise<io::Result<void>> publish_barrier(bool close) {
    auto pair = xpp::async<io::Result<void>>();
    if (!m_writer) {
      pair.second.resolve(io::Result<void>(xpp::err, io::Error::from_errno(EINVAL)));
      return std::move(pair.first);
    }

    BarrierState *state = new (std::nothrow) BarrierState(std::move(pair.second));
    if (!state) {
      pair.second.resolve(io::Result<void>(xpp::err, io::Error::from_errno(ENOMEM)));
      return std::move(pair.first);
    }

    if (close)
      xLogWriterClose(m_writer, &Writer::barrier_callback, state);
    else
      xLogWriterFlush(m_writer, &Writer::barrier_callback, state);
    return std::move(pair.first);
  }

  xLogWriter m_writer;
};

} // namespace _
} // namespace tracing
} // namespace xpp

#endif // XPP_TRACING_WRITER_H
