// expect: 'pending' may survive suspension; it has unverified type xpp::Promise
#include "support.h"

xpp::Promise<void> task() {
  auto pending = xpp::after(1);
  co_await xpp::after(1);
  co_await std::move(pending);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
