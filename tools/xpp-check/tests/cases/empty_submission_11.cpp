// expect: submission without a task
#include "support.h"

struct Runtime {
  XPP_CHECK_MIGRATABLE_ENTRY void migrate() {}
};
void submit(Runtime &runtime) {
  runtime.migrate();
}
