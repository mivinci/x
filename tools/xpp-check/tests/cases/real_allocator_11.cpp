#include <atomic>

#include <xpp/arc.h>
#include <xpp/task.h>

struct Allocator : xpp::GlobalAllocator {};
using Counter = xpp::Arc<std::atomic<int>, Allocator>;

void submit(xpp::Runtime &runtime, Counter counter) {
  // expect-error: task argument contains shared writable handle xpp::Arc
  runtime.spawn([](int, Counter) {}, 0, counter);
}
