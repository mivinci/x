// expect: pass
#include "support.h"

xpp::sys::Mutex<int> counter(0);

struct Wrapped {
  xpp::sys::MutexGuard<int> guard;
};

xpp::Promise<void> released() {
  {
    Wrapped state{counter.lock()};
    ++*state.guard;
  }
  co_await xpp::after(1);
}

xpp::Promise<void> outer() {
  co_await released();
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(released);
}

void submit_outer(demo::Runtime &runtime) {
  runtime.spawn_migratable(outer);
}
