// expect: must capture plain values by copy
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  std::size_t limit = 1;
  queue.condvar([&limit](const Queue &q) noexcept { return q.items.len() > limit; });
}
