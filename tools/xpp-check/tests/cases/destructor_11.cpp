// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;
struct Counted {
  ~Counted() {
    ++hits;
  }
};

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { Counted counted; });
}
