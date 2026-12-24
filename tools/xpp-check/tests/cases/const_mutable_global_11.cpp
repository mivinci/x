// expect: unsynchronized global or thread_local 'stats'
#include "support.h"

struct Stats {
  mutable int hits;
};
const Stats stats{0};

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { ++stats.hits; });
}
