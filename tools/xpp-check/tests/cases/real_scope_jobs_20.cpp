// expect: pass
#include <xpp/task.h>

int run(xpp::Runtime &runtime) {
  return runtime.block_on(
    [](int n) {
      return xpp::task::scope([n](xpp::task::Scope group) -> xpp::Promise<int> {
        xpp::task::JoinSet<int> jobs(group);
        jobs.spawn([n] { return n + 1; });
        auto result = co_await jobs.join_next();
        auto child  = group.spawn_local([group] { return group.is_cancelled() ? 0 : 1; });
        co_return result.unwrap_or(0) + co_await child;
      });
    },
    40);
}
