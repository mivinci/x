#include "support.h"

void submit_second(demo::Runtime &runtime) {
  int count = 0;
  runtime.spawn_migratable([&count] { ++count; });
}
