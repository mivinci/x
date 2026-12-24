// expect: unverified conversion to 'Wrapper'
#include "support.h"

int hits = 0;
struct Wrapper {
  Wrapper(int) {
    ++hits;
  }
};
void take(Wrapper) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take, 1);
}
