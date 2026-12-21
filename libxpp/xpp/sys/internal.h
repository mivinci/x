/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * Thread primitives shared by the runtime, channels and sys::Mutex<T>.
 * The mutex blocks the calling thread. Keep critical sections short and
 * release locks before polling a promise or calling user code.
 */

#ifndef XPP_SYS_INTERNAL_H
#define XPP_SYS_INTERNAL_H

#include <atomic>
#include <mutex>

namespace xpp {
namespace sys {
namespace _ {

using Mutex                        = std::mutex;
template <typename T> using Atomic = std::atomic<T>;
using Lock                         = std::unique_lock<Mutex>;

} // namespace _
} // namespace sys
} // namespace xpp

#endif // XPP_SYS_INTERNAL_H
