// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;
struct Item {
  int value = ++hits;
};
void task() {
  Item items[2] = {};
  (void)items;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
