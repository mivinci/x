/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_adapter.h — Internal: FsAdapter classes bridging xFsReq → PromiseResolver.
 *
 * Do not include directly — included by file_impl.h.
 */

#ifndef XPP_FS_FILE_ADAPTER_H
#define XPP_FS_FILE_ADAPTER_H

#include <exception>
#include <stdexcept>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/promise.h>
#include <xpp/vec.h>

#include <x/fs/fs.h>

namespace xpp {
namespace fs {
namespace _ {

/* ── FsAdapterBase ─────────────────────────────────────────────────── */

// The adapter and the dispatched operation each own a reference. A successful
// xFsReqCancel transfers the operation's reference back to the adapter. If
// dispatch wins, its callback can finish even after the promise is gone.
template <class T> class FsAdapterBase {
protected:
  struct Request : xFsReq {
    explicit Request(PromiseResolver<T> r) : xFsReq{}, resolver(std::move(r)) {}

    ~Request() {
      // File::close() handed us ownership. A queued close which was
      // cancelled or rejected must still release the descriptor.
      if (op == xFsOpClose && !done) {
        cb = nullptr;
        xFsReqSubmit(this);
      }
    }

    PromiseResolver<T>   resolver;
    Vec<char>            path_storage;
    Vec<char>            new_path;
    Option<Arc<Request>> pending;
  };

  explicit FsAdapterBase(PromiseResolver<T> r) : m_req(Arc<Request>::make(std::move(r))) {}

  ~FsAdapterBase() {
    if (xFsReqCancel(m_req.get()) == xErrno_Ok) m_req->pending = none;
  }

  FsAdapterBase(const FsAdapterBase &)            = delete;
  FsAdapterBase &operator=(const FsAdapterBase &) = delete;

  static Arc<Request> take(xFsReq *req) {
    return static_cast<Request *>(req)->pending.take();
  }

  void submit(xFsFunc complete) {
    // Workers borrow both NUL-terminated paths until completion or cancellation.
    // A filesystem path may contain bytes that are not UTF-8.
    m_req->path_storage = xpp::_::copy_c_string(m_req->path);
    m_req->path         = m_req->path_storage.data();
    m_req->cb      = complete;
    m_req->pending = m_req;
    if (m_req->op == xFsOpRename && (!m_req->path || !m_req->buf)) {
      m_req->result = xErrno_InvalidArg;
      complete(m_req.get());
      return;
    }
    auto cancel    = [](xFsReq *req) {
      take(req)->resolver.reject(std::make_exception_ptr(TaskCancelled()));
    };
    if (xFsReqSubmitManaged(m_req.get(), cancel) != xErrno_Pending) {
      m_req->pending = none;
      m_req->resolver.reject(std::make_exception_ptr(std::runtime_error("xFsReqSubmit failed")));
    }
  }

  Arc<Request> m_req;
};

/* ── Typed adapters ────────────────────────────────────────────────── */

class FsOpenAdapter : public FsAdapterBase<File> {
public:
  FsOpenAdapter(PromiseResolver<File> r, const char *path, int flags, int mode)
      : FsAdapterBase(std::move(r)) {
    m_req->op    = xFsOpOpen;
    m_req->path  = path;
    m_req->flags = flags;
    m_req->mode  = mode;
    submit([](xFsReq *req) {
      auto state = take(req);
      int  fd =
        req->result == xErrno_Ok ? static_cast<int>(reinterpret_cast<intptr_t>(req->out_file)) : -1;
      state->resolver.resolve(File(fd));
    });
  }
};

class FsIoAdapter : public FsAdapterBase<ssize_t> {
protected:
  FsIoAdapter(PromiseResolver<ssize_t> r, xFsOp op, xFile file, void *buf, size_t len, off_t offset)
      : FsAdapterBase(std::move(r)) {
    m_req->op     = op;
    m_req->file   = file;
    m_req->buf    = buf;
    m_req->len    = len;
    m_req->offset = offset;
    submit([](xFsReq *req) {
      auto state = take(req);
      state->resolver.resolve(req->result == xErrno_Ok ? req->retval
                                                       : static_cast<ssize_t>(-req->result));
    });
  }
};

class FsReadAdapter : public FsIoAdapter {
public:
  FsReadAdapter(PromiseResolver<ssize_t> r, xFile file, void *buf, size_t len, off_t offset)
      : FsIoAdapter(std::move(r), xFsOpRead, file, buf, len, offset) {}
};

class FsWriteAdapter : public FsIoAdapter {
public:
  FsWriteAdapter(PromiseResolver<ssize_t> r, xFile file, const void *buf, size_t len, off_t offset)
      : FsIoAdapter(std::move(r), xFsOpWrite, file, const_cast<void *>(buf), len, offset) {}
};

class FsStatAdapter : public FsAdapterBase<Stat> {
public:
  FsStatAdapter(PromiseResolver<Stat> r, const char *path) : FsAdapterBase(std::move(r)) {
    m_req->op   = xFsOpStat;
    m_req->path = path;
    submit([](xFsReq *req) {
      auto        state = take(req);
      const auto &s     = req->stat;
      state->resolver.resolve(req->result == xErrno_Ok ? Stat{s.size, s.mode, s.mtime, s.ctime}
                                                       : Stat{-1, 0, 0, 0});
    });
  }
};

class FsVoidAdapter : public FsAdapterBase<void> {
protected:
  using FsAdapterBase::FsAdapterBase;
  void submit_void() {
    submit([](xFsReq *req) {
      auto state = take(req);
      if (req->result == xErrno_Ok) {
        state->resolver.resolve();
        return;
      }
      // Keep the Promise<void> error contract even if formatting the
      // exception fails inside this C callback.
      try {
        state->resolver.reject(std::make_exception_ptr(std::runtime_error(xstrerror(req->result))));
      } catch (...) {
        state->resolver.reject(std::current_exception());
      }
    });
  }
};

class FsCloseAdapter : public FsVoidAdapter {
public:
  FsCloseAdapter(PromiseResolver<void> r, xFile file) : FsVoidAdapter(std::move(r)) {
    m_req->op   = xFsOpClose;
    m_req->file = file;
    submit_void();
  }
};

class FsMkdirAdapter : public FsVoidAdapter {
public:
  FsMkdirAdapter(PromiseResolver<void> r, const char *path, int mode)
      : FsVoidAdapter(std::move(r)) {
    m_req->op   = xFsOpMkdir;
    m_req->path = path;
    m_req->mode = mode;
    submit_void();
  }
};

class FsUnlinkAdapter : public FsVoidAdapter {
public:
  FsUnlinkAdapter(PromiseResolver<void> r, const char *path) : FsVoidAdapter(std::move(r)) {
    m_req->op   = xFsOpUnlink;
    m_req->path = path;
    submit_void();
  }
};

class FsRenameAdapter : public FsVoidAdapter {
public:
  FsRenameAdapter(PromiseResolver<void> r, const char *old_path, const char *new_path)
      : FsVoidAdapter(std::move(r)) {
    m_req->op       = xFsOpRename;
    m_req->path     = old_path;
    m_req->new_path = xpp::_::copy_c_string(new_path);
    m_req->buf      = m_req->new_path.data();
    if (new_path) m_req->offset = static_cast<off_t>(m_req->new_path.len() - 1);
    submit_void();
  }
};

class FsRmdirAdapter : public FsVoidAdapter {
public:
  FsRmdirAdapter(PromiseResolver<void> r, const char *path) : FsVoidAdapter(std::move(r)) {
    m_req->op   = xFsOpRmdir;
    m_req->path = path;
    submit_void();
  }
};

} // namespace _
} // namespace fs
} // namespace xpp

#endif // XPP_FS_FILE_ADAPTER_H
