// expect: contains shared writable handle xpp::Arc
#include "support.h"

#include <atomic>

#include <xpp/arc.h>

struct Allocator : xpp::GlobalAllocator {};
void take(xpp::Arc<std::atomic<int>, Allocator>) {}

void submit(demo::Runtime &runtime, xpp::Arc<std::atomic<int>, Allocator> counter) {
  runtime.spawn_migratable(take, counter);
}
