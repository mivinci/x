// expect: a condition needs `bool` or `Wake`
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  int calls = 0;
  queue.condvar([calls](const Queue &) mutable noexcept { return ++calls > 1; });
}
