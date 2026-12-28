// expect: pass
#include <xpp/task.h>

int submit(xpp::Runtime &runtime) {
  return runtime.block_on([] {
    return xpp::task::scope([](xpp::task::Scope group) -> xpp::Promise<int> {
      auto job   = xpp::spawn_blocking([](int value) { return value; }, 40);
      auto child = group.spawn_blocking([step = 2] { return step; });
      auto value = co_await job;
      co_return value + co_await child;
    });
  });
}
