// expect: 'lock' may survive suspension; it contains thread lock guard std::lock_guard
#include "support.h"

#include <mutex>

std::mutex mutex;

xpp::Promise<void> task() {
  std::lock_guard<std::mutex> lock(mutex);
  co_await xpp::after(1);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
