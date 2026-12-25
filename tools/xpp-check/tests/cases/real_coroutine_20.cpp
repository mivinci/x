// expect: pass
#include <atomic>

#include <xpp/arc.h>
#include <xpp/runtime.h>

xpp::Promise<int> later() {
  co_await xpp::after(1);
  co_return 1;
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(later);
  runtime.spawn([]() -> xpp::Promise<void> { co_await later(); });
}
