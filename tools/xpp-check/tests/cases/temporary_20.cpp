// expect: temporary may survive suspension
#include "support.h"

xpp::sys::Mutex<int> counter(0);

xpp::Promise<void> task() {
  co_await xpp::after(*counter.lock());
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
