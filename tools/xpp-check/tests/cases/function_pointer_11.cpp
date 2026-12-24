// expect: cannot verify the task body
#include "support.h"

void leaf() {}

void submit(demo::Runtime &runtime) {
  void (*pointer)() = leaf;
  runtime.spawn_migratable(pointer);
}
