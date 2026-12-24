// expect: mutable field 'checks'
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  mutable int checks;
};

void build(const xpp::sync::Mutex<Queue> &queue) {
  queue.condvar([](const Queue &q) noexcept { return ++q.checks > 1; });
}
