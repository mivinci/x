/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_adapter.h - Internal bridge from xFsReq to Promise<io::Result<T>>.
 */

#ifndef XPP_FS_FILE_ADAPTER_H
#define XPP_FS_FILE_ADAPTER_H

#include <exception>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

#include <x/fs/fs.h>

namespace xpp {
namespace fs {
namespace _ {

// Both the adapter and the dispatched operation hold a reference. A successful
// cancellation returns the worker's reference to the adapter. If dispatch wins,
// the callback can finish even after the promise has gone away.
template <class T> class FsAdapter {
  using Result = io::Result<T>;
  using Decode = Result (*)(const xFsReq &);

  struct Request : xFsReq {
    Request(PromiseResolver<Result> r, const xFsReq &req, Decode decode)
        : xFsReq(req), resolver(std::move(r)), decode(decode) {}

    ~Request() {
      // close() transferred ownership at submission. A queued close can be
      // cancelled or rejected before a worker takes the descriptor.
      if (op == xFsOpClose && !done) {
        cb = nullptr;
        xFsReqSubmit(this);
      }
    }

    PromiseResolver<Result> resolver;
    Decode                  decode;
    Vec<char>               path_storage;
    Vec<char>               new_path;
    Option<Arc<Request>>    pending;
  };

public:
  FsAdapter(PromiseResolver<Result> resolver, const xFsReq &req, Decode decode)
      : m_req(Arc<Request>::make(std::move(resolver), req, decode)) {
    if (!xEventLoopCurrent()) {
      m_req->resolver.resolve(Result(err, io::Error::from_xerrno(xErrno_InvalidContext)));
      return;
    }

    // Workers borrow both paths until completion. Filesystem paths may
    // contain arbitrary non-UTF-8 bytes and need their trailing NUL.
    m_req->path_storage = xpp::_::copy_c_string(req.path);
    m_req->path         = m_req->path_storage.data();
    if (req.op == xFsOpRename) {
      m_req->new_path = xpp::_::copy_c_string(static_cast<const char *>(req.buf));
      m_req->buf      = m_req->new_path.data();
    }
    m_req->cb      = complete;
    m_req->pending = m_req;
    auto rc        = xFsReqSubmitManaged(m_req.get(), cancel);
    if (rc != xErrno_Pending) {
      m_req->pending = none;
      m_req->resolver.resolve(Result(err, io::Error::from_xerrno(rc)));
    }
  }

  ~FsAdapter() {
    if (xFsReqCancel(m_req.get()) == xErrno_Ok) m_req->pending = none;
  }

  FsAdapter(const FsAdapter &)            = delete;
  FsAdapter &operator=(const FsAdapter &) = delete;

private:
  static void complete(xFsReq *req) {
    auto state = static_cast<Request *>(req)->pending.take();
    if (req->result == xErrno_Ok) {
      // Even an abandoned successful open must adopt and close its fd.
      state->resolver.resolve(state->decode(*req));
    } else {
      auto error =
        req->os_error ? io::Error::from_errno(req->os_error) : io::Error::from_xerrno(req->result);
      state->resolver.resolve(Result(err, error));
    }
  }

  static void cancel(xFsReq *req) {
    auto state = static_cast<Request *>(req)->pending.take();
    state->resolver.reject(std::make_exception_ptr(TaskCancelled()));
  }

  Arc<Request> m_req;
};

template <class T>
Promise<io::Result<T>> submit(const xFsReq &req, io::Result<T> (*decode)(const xFsReq &)) {
  return xpp::_::adapt_on_loop<io::Result<T>, FsAdapter<T>>(req, decode);
}

inline Promise<io::Result<void>> submit_void(const xFsReq &req) {
  return submit<void>(req, [](const xFsReq &) { return io::Result<void>(ok); });
}

} // namespace _
} // namespace fs
} // namespace xpp

#endif // XPP_FS_FILE_ADAPTER_H
