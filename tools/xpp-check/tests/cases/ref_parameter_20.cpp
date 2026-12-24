// expect: coroutine parameter 'value' is a borrowed reference
#include "support.h"

xpp::Promise<void> child(const int &value) {
  co_await xpp::after(value);
}
xpp::Promise<void> task() {
  co_await child(1);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
