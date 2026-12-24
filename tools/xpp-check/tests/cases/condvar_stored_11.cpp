// expect: cannot verify the condvar predicate
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  auto ready = [](const Queue &q) noexcept { return q.closed; };
  queue.condvar(ready);
}
