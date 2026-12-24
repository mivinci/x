// expect: result contains thread-bound xpp::Rc
#include "support.h"

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { return xpp::Rc<int>::make(1); });
}
