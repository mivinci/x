// expect: cannot verify this callback
#include "support.h"

void task() {
  auto next = [] {};
  xpp::after(1).then(next);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
