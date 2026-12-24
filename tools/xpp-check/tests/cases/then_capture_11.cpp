// expect: borrowed capture
#include "support.h"

void task() {
  int local = 0;
  xpp::after(1).then([&local] { ++local; });
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
