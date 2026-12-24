// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

#include <tuple>

int hits = 0;
struct Pair {
  int value;
};
template <int I> int get(Pair) {
  ++hits;
  return 0;
}
namespace std {
template <> struct tuple_size<Pair> : integral_constant<size_t, 1> {};
template <> struct tuple_element<0, Pair> {
  using type = int;
};
} // namespace std
void task() {
  auto [value] = Pair{1};
  (void)value;
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
