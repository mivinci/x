// expect: 'guard' may survive suspension
#include "support.h"

#include <xpp/sync/mutex.h>

xpp::Promise<void> task() {
  xpp::sync::Mutex<int> mutex(0);
  auto                  guard = co_await mutex.lock();
  co_await xpp::after(1);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
