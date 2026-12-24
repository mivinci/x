// expect: task argument contains thread-bound xpp::Rc
#include "support.h"

void use(int) {}
void take(xpp::Rc<int>) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take, xpp::Rc<int>::make(7));
}
