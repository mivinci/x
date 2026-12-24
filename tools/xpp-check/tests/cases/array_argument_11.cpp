// expect: is an array that may decay to a pointer
#include "support.h"

void use(const int *) {}

void submit(demo::Runtime &runtime) {
  int values[2] = {1, 2};
  runtime.spawn_migratable(use, values);
}
