#include <xpp/task.h>

void task() {}

void submit(xpp::Runtime &runtime, xpp::task::Scope group) {
  // expect-error: cannot verify an indirect use of a migratable entry
  auto runtime_entry = &xpp::Runtime::spawn_blocking<void (&)()>;
  (runtime.*runtime_entry)(task);
  // expect-error: cannot verify an indirect use of a migratable entry
  auto task_entry = &xpp::task::spawn_blocking<void (&)()>;
  (*task_entry)(task);
  // expect-error: cannot verify an indirect use of a migratable entry
  auto exported_entry = &xpp::spawn_blocking<void (&)()>;
  (*exported_entry)(task);
  // expect-error: cannot verify an indirect use of a migratable entry
  auto scope_entry = &xpp::task::Scope::spawn_blocking<void (&)()>;
  (group.*scope_entry)(task);
}
