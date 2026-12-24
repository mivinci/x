// expect: borrowed capture
#include "support.h"

// The sibling translation unit contains the invalid submission.
void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { return 42; });
}
