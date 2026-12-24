#include <mutex>

#include <xpp/task.h>

static std::mutex shared;

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    int local = 7;
    // expect-error: borrowed capture in a migratable task
    return xpp::task::scope([&local](xpp::task::Scope) { return local; });
  });
  runtime.spawn([] {
    xpp::task::Local<int> key;
    return key.with(7, [key]() -> xpp::Promise<int> {
      std::lock_guard<std::mutex> guard(shared);
      // expect-error: 'guard' may survive suspension
      co_await xpp::task::yield_now();
      co_return key.get().unwrap_or(-1);
    });
  });
}
