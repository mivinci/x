// expect: cannot verify an inherited constructor
#include "support.h"

int hits = 0;
struct Base {
  Base(int) {
    ++hits;
  }
};
struct Derived : Base {
  using Base::Base;
};
void task() {
  Derived derived(1);
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
