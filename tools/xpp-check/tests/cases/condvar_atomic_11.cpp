// expect: external state 'ready'
#include <atomic>

#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
};

std::atomic<bool> ready(false);

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &) noexcept { return ready.load(); });
}
