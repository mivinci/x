// expect: cannot verify an indirect call
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  bool (*ready)() noexcept;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return q.ready(); });
}
