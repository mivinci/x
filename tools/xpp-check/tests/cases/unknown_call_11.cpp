// expect: cannot verify function 'hidden': no visible definition
#include "support.h"

void hidden();
void task() {
  hidden();
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
