// expect: coroutine lambda has captures
#include "support.h"

void submit(demo::Runtime &runtime) {
  int value = 1;
  runtime.spawn_migratable([value]() -> xpp::Promise<void> { co_await xpp::after(value); });
}
