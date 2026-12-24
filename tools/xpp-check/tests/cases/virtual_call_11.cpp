// expect: cannot verify a virtual call
#include "support.h"

struct Base {
  virtual void run() {}
};
void use(Base &base) {
  base.run();
}
void task() {
  Base base;
  use(base);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
