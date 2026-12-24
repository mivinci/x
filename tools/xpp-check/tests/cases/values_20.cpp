// expect: pass
#include "support.h"

#include <string>

struct Job {
  int  value;
  void submit(demo::Runtime &runtime) {
    runtime.spawn_migratable([*this] { return value; });
  }
};

xpp::Promise<int> child(int value) {
  co_await xpp::after(1);
  co_return value;
}

xpp::Promise<void> parent(std::string name) {
  const int first = co_await child(1);
  int       sum   = first + co_await child(2);
  co_await xpp::after(sum + name.size());
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(parent, std::string("x"));
}
