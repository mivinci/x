// expect: borrowed capture
#include <xpp/executor.h>
#include <xpp/join_set.h>

void submit(xpp::Runtime &runtime, xpp::JoinSet<void> &set) {
  int local = 0;
  set.spawn_on(runtime.executor(), [&local] { ++local; });
}
