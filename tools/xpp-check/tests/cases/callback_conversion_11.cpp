// expect: callback needs an unverified conversion
#include "support.h"

int hits = 0;
struct Wrapper {
  Wrapper(int) {
    ++hits;
  }
};

void task() {
  xpp::resolve(1).then([](Wrapper) {});
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
