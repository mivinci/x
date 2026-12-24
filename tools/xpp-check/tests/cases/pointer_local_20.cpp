// expect: 'pointer' may survive suspension; it is a raw pointer
#include "support.h"

xpp::Promise<void> task() {
  int  value   = 0;
  int *pointer = &value;
  co_await xpp::after(1);
  *pointer = 1;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
