// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int                                                hits = 0;
template <class F> XPP_CHECK_MIGRATABLE_ENTRY void wrapper(F &&) {
  ++hits;
}
void task() {
  wrapper([] {});
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
