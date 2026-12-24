// expect: has field Box::value that is a raw pointer
#include "support.h"

struct Box {
  int *value;
};

void submit(demo::Runtime &runtime) {
  Box box{nullptr};
  runtime.spawn_migratable([box] {});
}
