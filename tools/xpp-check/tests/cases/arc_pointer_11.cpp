// expect: cannot verify library call 'xpp::Arc::get'
#include "support.h"

#include <atomic>

#include <xpp/arc.h>

void task(xpp::Arc<std::atomic<int>> counter) {
  *counter.get() = 1;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task, xpp::Arc<std::atomic<int>>::make(0));
}
