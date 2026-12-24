// expect: has unverified type std::unique_ptr
#include "support.h"

#include <memory>

struct Deleter {
  void operator()(int *) const {}
};
void take(std::unique_ptr<int, Deleter>) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take, std::unique_ptr<int, Deleter>());
}
