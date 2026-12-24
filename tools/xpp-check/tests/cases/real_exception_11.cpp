#include <xpp/task.h>

struct Borrowed {
  int *value;
};

xpp::sys::Mutex<int> counter(0);

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    int value = 0;
    // expect-error: exception object has field Borrowed::value that is a raw pointer
    throw Borrowed{&value};
  });
  runtime.spawn([] {
    return xpp::resolve().then([] {
      // expect-error: exception object contains thread lock guard xpp::sys::MutexGuard
      throw counter.lock();
    });
  });
}
