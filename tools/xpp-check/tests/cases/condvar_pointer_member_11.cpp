// expect: reads through a pointer
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  const int *limit;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return *q.limit > 0; });
}
