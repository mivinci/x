#include <xpp/task.h>

void submit(xpp::Runtime &runtime, xpp::task::Scope group, xpp::task::JoinSet<int> &jobs) {
  int n = 0;
  // expect-error: borrowed capture in a migratable task
  runtime.block_on([&n] { ++n; });
  // expect-error: borrowed capture in a migratable task
  xpp::spawn([&n] { ++n; }).detach();
  // expect-error: borrowed capture in a migratable task
  group.spawn([&n] { ++n; });
  // expect-error: borrowed capture in a migratable task
  jobs.spawn([&n] { return ++n; });
  runtime.spawn([] {
    int local = 0;
    // expect-error: borrowed capture in a migratable task
    return xpp::spawn_local([&local] { return ++local; }).join();
  });
  runtime.spawn([] {
    // expect-error: scope parameter is a borrowed reference
    return xpp::task::scope([](const xpp::task::Scope &) {});
  });
}
