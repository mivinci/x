// expect: parameters do not match the submitted arguments
#include "support.h"

int  hits = 0;
void take(int = hits++) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take);
}
