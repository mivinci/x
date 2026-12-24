#include <xpp/task.h>

int released;
struct Failure {
  ~Failure() {
    // expect-error: access to unsynchronized global or thread_local 'released'
    ++released;
  }
};

xpp::Promise<void> fail(bool indirect) {
  co_await xpp::task::yield_now();
  if (indirect) {
    int n = 0;
    // expect-error: exception object is a raw pointer
    throw &n;
  }
  throw Failure{};
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(fail, true);
}
