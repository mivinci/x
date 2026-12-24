// expect: must capture plain values by copy
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

struct Service {
  std::size_t limit;
  void        build(const xpp::sync::Mutex<Queue> &queue) {
    queue.condvar([this](const Queue &q) noexcept { return q.items.len() > limit; });
  }
};
