// expect: contains thread-bound xpp::Rc
#include <xpp/executor.h>
#include <xpp/rc.h>

void submit(xpp::Runtime &runtime) {
  auto message = xpp::Rc<int>::make(7);
  runtime.spawn([message] { return *message; });
}
