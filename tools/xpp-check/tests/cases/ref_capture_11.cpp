// expect: borrowed capture
#include "support.h"

void submit(demo::Runtime &runtime) {
  int count = 0;
  runtime.spawn_migratable([&count] { ++count; });
}
