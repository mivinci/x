// expect: 'state' may survive suspension; it has field Wrapped::guard
#include "support.h"

xpp::sys::Mutex<int> counter(0);

struct Wrapped {
  xpp::sys::MutexGuard<int> guard;
};

xpp::Promise<void> held() {
  Wrapped state{counter.lock()};
  co_await xpp::after(1);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(held);
}
