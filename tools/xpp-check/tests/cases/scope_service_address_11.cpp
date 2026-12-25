// expect: indirect use of a migratable entry
#include <xpp/task.h>

void leaf() {}

void submit(xpp::Runtime &runtime, xpp::task::Scope group) {
  auto entry = &xpp::task::Scope::spawn_service<void (&)()>;
  (group.*entry)(leaf);
  runtime.spawn([group] {
    auto local = &xpp::task::Scope::spawn_local_service<void (&)()>;
    (group.*local)(leaf);
  });
}
