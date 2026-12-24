#include <xpp/select.h>
#include <xpp/task.h>

static int shared;

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    // expect-error: access to unsynchronized global or thread_local 'shared'
    return XPP_SELECT((xpp::resolve(1), [](int n) { return shared += n; }));
  });
  runtime.spawn([] {
    // expect-error: callback parameter is a borrowed reference
    return XPP_SELECT((xpp::resolve(1), [](const int &n) { return n; }));
  });
  runtime.spawn([] {
    auto handler = [] { return 42; };
    // expect-error: cannot verify this callback
    return XPP_SELECT((xpp::resolve(), handler));
  });
}
