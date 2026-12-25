// expect: indirect use of a migratable entry
#include <xpp/runtime.h>

void leaf() {}

void submit(xpp::Runtime &runtime) {
  auto entry = &xpp::Runtime::spawn<void (&)()>;
  (runtime.*entry)(leaf);
}
