// expect: task argument contains thread-bound xpp::Rc
#include <xpp/rc.h>
#include <xpp/runtime.h>

void take(xpp::Rc<int>) {}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(take, xpp::Rc<int>::make(1)).detach();
}
