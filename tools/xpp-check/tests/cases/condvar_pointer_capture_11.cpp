// expect: capture 'limit' is not an immutable value
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

void build(const xpp::sync::Mutex<Queue> &queue, const int *limit) {
  queue.condvar([limit](const Queue &q) noexcept { return q.closed && limit; });
}
