// expect: borrowed capture
#include "support.h"

void submit(demo::Runtime &runtime) {
  int value = 1;
  runtime.spawn_migratable([value] {});
  auto later = [](auto &target) {
    int count = 0;
    target.spawn_migratable([&count] {});
  };
  later(runtime);
}
