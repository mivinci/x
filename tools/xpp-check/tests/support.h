#pragma once
#include <xpp/promise.h>
#include <xpp/rc.h>
#include <xpp/sys/mutex.h>
#include <xpp_check/annotations.h>

// Exercise custom annotated entry points alongside the real runtime.
namespace demo {
struct Runtime {
  template <class F, class... A> XPP_CHECK_MIGRATABLE_ENTRY void spawn_migratable(F &&, A &&...) {}
};
} // namespace demo
