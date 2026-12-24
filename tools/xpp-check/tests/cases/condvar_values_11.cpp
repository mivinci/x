// expect: pass
#include <xpp/sync/mutex.h>
#include <xpp/vec.h>

struct Queue {
  xpp::Vec<int> items;
  bool          closed;
  int           slots[4];
  std::size_t   size() const noexcept {
    return items.len();
  }
};
struct Limits {
  std::size_t low;
  std::size_t high[2];
};
constexpr int kBusy = 3;

void build(const xpp::sync::Mutex<Queue> &queue) {
  std::size_t min_items = 8;
  Limits      limits{1, {2, 3}};
  queue.condvar([min_items](const Queue &q) noexcept { return q.size() >= min_items; });
  queue.condvar([](const Queue &q) noexcept {
    if (q.closed) return xpp::sync::Wake::All;
    return q.items.empty() ? xpp::sync::Wake::None : xpp::sync::Wake::One;
  });
  queue.condvar([limits](const Queue &q) noexcept {
    int total = 0;
    for (int i = 0; i < 4; ++i)
      total += q.slots[i];
    return total > kBusy && q.items.len() > limits.high[0];
  });
}
