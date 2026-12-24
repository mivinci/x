// expect: unsynchronized global or thread_local 'destroyed'
#include "support.h"

int destroyed = 0;

struct Service {
  ~Service() {
    ++destroyed;
  }

  void submit(demo::Runtime &runtime) {
    runtime.spawn_migratable([*this] {});
  }
};
