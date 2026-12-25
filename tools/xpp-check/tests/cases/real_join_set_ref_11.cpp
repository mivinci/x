// expect: borrowed capture
#include <xpp/runtime.h>
#include <xpp/task/join_set.h>

void submit(xpp::Runtime &runtime, xpp::task::JoinSet<void> &set) {
  int local = 0;
  set.spawn_on(runtime.executor(), [&local] { ++local; });
}
