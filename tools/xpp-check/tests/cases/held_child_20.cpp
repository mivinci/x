// expect: 'state' may survive suspension
// expect: reached through call to 'held'
#include "support.h"

xpp::sys::Mutex<int> counter(0);

struct Wrapped {
  xpp::sys::MutexGuard<int> guard;
};

xpp::Promise<void> held() {
  Wrapped state{counter.lock()};
  co_await xpp::after(1);
}

xpp::Promise<void> outer() {
  co_await held();
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(outer);
}
