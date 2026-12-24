#include <atomic>

#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  std::atomic<bool> ready;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  // expect-error: condvar predicate cannot verify library call
  queue.condvar([](const Queue &q) noexcept { return q.ready.load(); });
}
