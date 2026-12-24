// expect: pass
#include "support.h"

#include <atomic>
#include <string>

std::atomic<int> total(0);

int twice(int value) {
  return value * 2;
}

void submit(demo::Runtime &runtime) {
  static std::atomic<int> count(0);
  runtime.spawn_migratable([] { ++count; });
  const int   value = 4;
  std::string text("hello");
  runtime.spawn_migratable([value] { return xpp::resolve(twice(value)); });
  runtime.spawn_migratable([text] {
    total += static_cast<int>(text.size());
    return xpp::after(1).then([text] { return xpp::resolve(text); });
  });
  runtime.spawn_migratable(twice, 3);
}
