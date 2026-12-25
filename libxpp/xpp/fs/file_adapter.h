/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_adapter.h - Internal bridge from xFsReq to Promise<io::Result<T>>.
 */

#ifndef XPP_FS_FILE_ADAPTER_H
#define XPP_FS_FILE_ADAPTER_H

#include <cstdint>
#include <exception>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/error.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

#include <x/fs/fs.h>

namespace xpp {
namespace fs {
namespace _ {

inline io::Error error_from_request(const xFsReq &req) {
  return req.os_error ? io::Error::from_errno(req.os_error) : io::Error::from_xerrno(req.result);
}

/// Owned native path storage. Native paths are stored as terminated bytes on
/// Unix and wide UTF-16 on Windows. Narrow C strings are always terminated
/// bytes. Option distinguishes a missing path from a present empty one.
class PathStorage {
public:
  static io::Result<PathStorage> from_native(Path path) {
    const auto text = path.as_os_str();
    if (text.contains_nul()) return err(io::Error(io::ErrorKind::InvalidInput));
#ifdef _WIN32
    PathStorage out;
    auto        units = text.as_native();
    if (units.size() == SIZE_MAX) return err(io::Error::from_xerrno(xErrno_NoMemory));
    Vec<OsChar> wide;
    if (wide.try_reserve(units.size() + 1).is_err())
      return err(io::Error::from_xerrno(xErrno_NoMemory));
    wide.extend_from_slice(units);
    wide.push(OsChar{});
    out.m_wide = some(std::move(wide));
    return ok(std::move(out));
#else
    auto narrow = path.to_c_string();
    if (!narrow) return err(io::Error(io::ErrorKind::InvalidInput));
    PathStorage out;
    out.m_narrow = some(std::move(narrow).unwrap());
    return ok(std::move(out));
#endif
  }

  static io::Result<PathStorage> from_narrow(const char *path) {
    if (!path) return err(io::Error(io::ErrorKind::InvalidInput));
    PathStorage out;
    out.m_narrow = some(CString(path));
    return ok(std::move(out));
  }

#ifdef _WIN32
  bool is_wide() const noexcept {
    return m_wide.is_some();
  }
#endif
  const char *narrow() const noexcept {
    return m_narrow ? m_narrow.unwrap().c_str() : nullptr;
  }
#ifdef _WIN32
  const OsChar *wide() const noexcept {
    return m_wide ? m_wide.unwrap().data() : nullptr;
  }
#endif

private:
  Option<CString> m_narrow;
#ifdef _WIN32
  Option<Vec<OsChar>> m_wide;
#endif
};

inline void attach_paths(xFsReq &req, const PathStorage &path, const PathStorage &new_path) {
  req.path = path.narrow();
#ifdef _WIN32
  req.wide_path = path.wide();
#endif
  if (req.op != xFsOpRename) return;
#ifdef _WIN32
  if (new_path.is_wide()) {
    req.buf = const_cast<OsChar *>(new_path.wide());
    return;
  }
#endif
  req.buf = const_cast<char *>(new_path.narrow());
}

// Both the adapter and the dispatched operation hold a reference. A successful
// cancellation returns the worker's reference to the adapter. If dispatch wins,
// the callback can finish even after the promise has gone away.
template <class T> class FsAdapter {
  using Result = io::Result<T>;
  using Decode = Result (*)(const xFsReq &);

  struct Request : xFsReq {
    Request(PromiseResolver<Result> r, const xFsReq &req, PathStorage path, PathStorage new_path,
            Decode decode)
        : xFsReq(req), resolver(std::move(r)), decode(decode), path_storage(std::move(path)),
          new_path_storage(std::move(new_path)) {
      attach_paths(*this, path_storage, new_path_storage);
    }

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
    PathStorage             path_storage;
    PathStorage             new_path_storage;
    Option<Arc<Request>>    pending;
  };

public:
  FsAdapter(PromiseResolver<Result> resolver, const xFsReq &req, Decode decode)
      : FsAdapter(std::move(resolver), req, PathStorage(), PathStorage(), decode) {}

  FsAdapter(PromiseResolver<Result> resolver, const xFsReq &req, PathStorage path,
            PathStorage new_path, Decode decode)
      : m_req(Arc<Request>::make(std::move(resolver), req, std::move(path), std::move(new_path),
                                 decode)) {
    if (!xEventLoopCurrent()) {
      m_req->resolver.resolve(Result(err, io::Error::from_xerrno(xErrno_InvalidContext)));
      return;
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
      state->resolver.resolve(Result(err, error_from_request(*req)));
    }
  }

  static void cancel(xFsReq *req) {
    auto state = static_cast<Request *>(req)->pending.take();
    state->resolver.reject(std::make_exception_ptr(TaskCancelled()));
  }

  Arc<Request> m_req;
};

template <class T>
Promise<io::Result<T>> submit(const xFsReq &req, PathStorage path, PathStorage new_path,
                              io::Result<T> (*decode)(const xFsReq &)) {
  return xpp::_::adapt_on_loop<io::Result<T>, FsAdapter<T>>(req, std::move(path),
                                                            std::move(new_path), decode);
}

template <class T>
Promise<io::Result<T>> submit(const xFsReq &req, io::Result<T> (*decode)(const xFsReq &)) {
  return xpp::_::adapt_on_loop<io::Result<T>, FsAdapter<T>>(req, decode);
}

inline io::Result<void> decode_void(const xFsReq &) {
  return io::Result<void>(ok);
}

inline Promise<io::Result<void>> submit_void(const xFsReq &req, PathStorage path,
                                             PathStorage new_path) {
  return submit<void>(req, std::move(path), std::move(new_path), decode_void);
}

inline Promise<io::Result<void>> submit_void(const xFsReq &req) {
  return submit<void>(req, decode_void);
}

} // namespace _
} // namespace fs
} // namespace xpp

#endif // XPP_FS_FILE_ADAPTER_H
