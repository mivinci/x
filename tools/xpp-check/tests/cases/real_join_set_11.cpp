// expect: pass
#include <xpp/runtime.h>
#include <xpp/task/join_set.h>

// A local submission stays on this loop. The executor may belong to another thread.
void submit(xpp::Runtime &runtime, xpp::task::JoinSet<void> &set) {
  int local = 0;
  set.spawn_local([&local] { ++local; });
  set.spawn_on(runtime.executor(), [] {});
}
