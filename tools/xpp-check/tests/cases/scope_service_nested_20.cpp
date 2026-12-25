// expect: pass
#include <xpp/task.h>

int submit(xpp::Runtime &runtime) {
  return runtime.block_on([] {
    return xpp::task::scope([](xpp::task::Scope group) -> xpp::Promise<int> {
      auto service = group.spawn_service([group] { return group.is_cancelled() ? 0 : 1; });
      auto local   = group.spawn_local_service([group] { return group.is_cancelled() ? 0 : 1; });
      auto joined  = co_await service;
      co_return joined + co_await local;
    });
  });
}
