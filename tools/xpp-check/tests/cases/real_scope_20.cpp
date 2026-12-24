// expect: pass
#include <xpp/task.h>

static const xpp::task::Local<int> request;

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    return request.with(7, [] {
      return xpp::task::scope_for(1000, [](xpp::task::Scope) -> xpp::Promise<int> {
        co_await xpp::task::yield_now();
        co_return request.get().unwrap_or(-1);
      });
    });
  });
}
