// expect: cannot verify the task body
#include <utility>

#include <xpp/executor.h>
#include <xpp_check/annotations.h>

// An annotation does not make a user's forwarding wrapper trusted.
template <class F> XPP_CHECK_MIGRATABLE_ENTRY void run(xpp::Runtime &runtime, F &&fn) {
  runtime.spawn(std::forward<F>(fn));
}

void submit(xpp::Runtime &runtime) {
  run(runtime, [] {});
}
