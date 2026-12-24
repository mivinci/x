// expect: pass
#include <xpp/select.h>
#include <xpp/task.h>

static int increment(int value) {
  return value + 1;
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    return XPP_SELECT((xpp::priority(xpp::task::cancelled()), [] { return -1; }),
                      (xpp::resolve(7), increment),
                      (xpp::after(10), [] { return xpp::resolve(0); }));
  });
}
