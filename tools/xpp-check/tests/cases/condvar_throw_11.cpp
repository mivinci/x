// expect: condvar predicate may throw
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

bool closed(const Queue &q) noexcept {
  if (!q.closed) throw 1;
  return true;
}

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return closed(q); });
}
