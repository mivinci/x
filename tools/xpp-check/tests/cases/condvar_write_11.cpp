// expect: writes outside its own locals
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return const_cast<Queue &>(q).closed = true; });
}
