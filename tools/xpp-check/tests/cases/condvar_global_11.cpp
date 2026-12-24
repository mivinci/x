// expect: external state 'limit'
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

int limit = 1;

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return q.items.len() > std::size_t(limit); });
}
