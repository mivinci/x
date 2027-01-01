/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_INBOX_H
#define XPP_RTC_INBOX_H

#include <deque>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/option.h>
#include <xpp/promise/waker.h>
#include <xpp/scheduler.h>

namespace xpp {
namespace rtc {
namespace _ {

inline void wake_waiter(Option<PromiseWaker> wake) noexcept {
  if (!wake) return;
  XPP_TRY {
    wake.unwrap().wake();
  }
  XPP_CATCH(...) {
    xpp::_::LoopDispatch::callback_failed();
  }
}

template <class T> struct Inbox {
  std::deque<T>        items;
  const void          *consumer = nullptr;
  Option<PromiseWaker> waker;
  bool                 error_delivered = false;

  Option<PromiseWaker> ready(bool ended) {
    if (ended || !items.empty()) return waker.take();
    return none;
  }
};

} // namespace _
} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_INBOX_H
