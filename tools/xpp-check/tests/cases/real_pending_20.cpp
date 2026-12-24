#include <utility>

#include <xpp/task.h>

xpp::Promise<void> delayed(bool first) {
  auto pending = xpp::task::yield_now();
  if (first) {
    co_await std::move(pending);
  } else {
    // expect-error: 'pending' may survive suspension
    co_await xpp::task::consume_budget();
  }
}

void submit(xpp::Runtime &runtime, xpp::Promise<void> erased) {
  runtime.spawn(delayed, false);
  // expect-error: task argument has unverified type xpp::Promise
  runtime.spawn([](xpp::Promise<void> p) { return p; }, std::move(erased));
}
