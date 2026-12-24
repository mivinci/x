// expect: borrowed capture
#include "support.h"

struct Service {
  int  hits;
  void start(demo::Runtime &runtime) {
    runtime.spawn_migratable([this] { ++hits; });
  }
};
