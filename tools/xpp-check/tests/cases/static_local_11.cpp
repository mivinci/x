// expect: unsynchronized global or thread_local 'shared'
// expect: unsynchronized global or thread_local 'per_thread'
#include "support.h"

void submit(demo::Runtime &runtime) {
  static int              shared     = 0;
  static thread_local int per_thread = 0;
  runtime.spawn_migratable([] { ++shared; });
  runtime.spawn_migratable([] { ++per_thread; });
}
