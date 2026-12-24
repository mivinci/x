// expect: indirect use of a migratable entry
#include <xpp/executor.h>

void leaf() {}

void submit(xpp::Runtime &runtime) {
  auto entry = &xpp::Runtime::spawn<void (&)()>;
  (runtime.*entry)(leaf);
}
