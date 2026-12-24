// expect: capture 'message' contains thread-bound xpp::Rc
#include "support.h"

void submit(demo::Runtime &runtime) {
  auto message = xpp::Rc<int>::make(7);
  runtime.spawn_migratable([message] { return xpp::resolve(*message); });
}
