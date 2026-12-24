// expect: borrowed capture
#include "support.h"

template <class R> void forward(R &runtime) {
  int count = 0;
  runtime.spawn_migratable([&count] {});
}

void submit(demo::Runtime &runtime) {
  forward(runtime);
}
