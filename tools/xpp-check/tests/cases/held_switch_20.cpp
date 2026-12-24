// expect: 'guard' may survive suspension
#include "support.h"

xpp::sys::Mutex<int> counter(0);

xpp::Promise<void> task(int which) {
  switch (which) {
  case 0:
    auto guard = counter.lock();
    co_await xpp::after(1);
  }
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task, 0);
}
