// expect: cannot verify the task body
#include "support.h"

xpp::Promise<void> hidden();

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(hidden);
}
