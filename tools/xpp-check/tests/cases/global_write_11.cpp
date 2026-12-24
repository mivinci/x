// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { ++hits; });
}
