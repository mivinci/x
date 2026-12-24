// expect: indirect use of a migratable entry
#include "support.h"

void leaf() {}

void submit(demo::Runtime &runtime) {
  auto entry = &demo::Runtime::spawn_migratable<void (&)()>;
  (runtime.*entry)(leaf);
}
