// expect: cannot verify an indirect call
#include "support.h"

void leaf() {}
void (*pointer)() = leaf;
void task() {
  pointer();
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
