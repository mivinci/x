// expect: cannot verify this operator co_await
#include "support.h"

int hits = 0;
struct Value {
  int number;
};
struct Awaiter {
  bool await_ready() const noexcept {
    return true;
  }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  void await_resume() const {
    ++hits;
  }
};
// Preferred over the library's operator co_await template.
Awaiter operator co_await(xpp::Promise<Value> &&) {
  return Awaiter();
}
xpp::Promise<void> task() {
  co_await xpp::resolve(Value{1});
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
