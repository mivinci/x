// expect: pass
#include <xpp/executor.h>
#include <xpp/task.h>

// Both stay on the current loop, so only the Runtime submission is checked.
void submit(xpp::Runtime &runtime) {
  int local = 0;
  xpp::task::spawn_local([&local] { ++local; });
  xpp::spawn_local([&local] { ++local; }).detach();
  runtime.spawn([] {});
}
