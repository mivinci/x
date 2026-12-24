#include <xpp/task.h>

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    auto callback = [](int n) { return n; };
    // expect-error: cannot verify this callback
    return xpp::resolve(1).then(callback);
  });
  runtime.spawn([] {
    // expect-error: callback parameter is a borrowed reference
    return xpp::resolve(1).then([](const int &n) { return n; });
  });
  runtime.spawn([] {
    auto child = [] {};
    // expect-error: cannot verify the task body
    return xpp::task::spawn(child).join();
  });
}
