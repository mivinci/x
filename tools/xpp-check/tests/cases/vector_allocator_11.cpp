// expect: has unverified type std::vector
#include "support.h"

#include <cstddef>
#include <vector>

template <class T> struct Allocator {
  typedef T value_type;
  T        *allocate(std::size_t count);
  void      deallocate(T *data, std::size_t count);
};
void take(std::vector<int, Allocator<int>>) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take, std::vector<int, Allocator<int>>());
}
