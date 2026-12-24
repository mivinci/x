// expect: borrowed capture
#include "support.h"

// The invalid submission comes from a linked library's INTERFACE_SOURCES.
void submit_first(demo::Runtime &runtime) {
  runtime.spawn_migratable([] {});
}
