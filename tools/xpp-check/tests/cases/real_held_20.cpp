// expect: 'guard' may survive suspension
#include <xpp/executor.h>

xpp::sys::Mutex<int> counter(0);

xpp::Promise<void> task() {
  auto guard = counter.lock();
  co_await xpp::after(1);
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(task);
}
