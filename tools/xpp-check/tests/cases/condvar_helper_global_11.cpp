// expect: external state 'calls'
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

int calls = 0;

bool closed(const Queue &q) noexcept {
  ++calls;
  return q.closed;
}

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return closed(q); });
}
