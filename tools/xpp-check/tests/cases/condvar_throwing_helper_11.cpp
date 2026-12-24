// expect: may throw: 'closed' is not noexcept
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

bool closed(const Queue &q) {
  return q.closed;
}

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return closed(q); });
}
