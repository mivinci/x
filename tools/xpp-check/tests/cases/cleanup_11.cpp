// expect: cannot verify a cleanup function
#include "support.h"

int  hits = 0;
void bump(int *) {
  ++hits;
}
void task() {
  __attribute__((cleanup(bump))) int value = 0;
  (void)value;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
