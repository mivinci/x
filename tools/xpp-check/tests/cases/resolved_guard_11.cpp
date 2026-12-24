// expect: result contains thread lock guard xpp::sys::MutexGuard
#include "support.h"

xpp::sys::Mutex<int> counter(0);

void task() {
  auto pending = xpp::resolve(counter.lock());
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
