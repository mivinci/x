#include <xpp/task.h>

void submit(xpp::Runtime &runtime, xpp::task::Scope group) {
  int local = 0;
  // expect-error: borrowed capture in a migratable task
  group.spawn_service([&local] { ++local; });
  runtime.spawn([group] {
    int childLocal = 0;
    // expect-error: borrowed capture in a migratable task
    group.spawn_local_service([&childLocal] { ++childLocal; });
  });
}
