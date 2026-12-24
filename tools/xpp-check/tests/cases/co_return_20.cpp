// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;
struct Wrapper {
  Wrapper(int) {
    ++hits;
  }
};

xpp::Promise<Wrapper> task() {
  co_await xpp::after(1);
  co_return 1;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
