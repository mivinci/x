// expect: pass
#include <xpp/task.h>

void submit(xpp::Runtime &runtime, xpp::task::Scope group) {
  int local = 0;
  group.spawn_local_service([&local] { ++local; });
  group.spawn_service([] {});
  runtime.spawn([group] {
    group.spawn_service([] {});
    group.spawn_local_service([] {});
  });
}
