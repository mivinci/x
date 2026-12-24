#include <xpp/task.h>

xpp::sys::Mutex<int> counter(0);

struct State {
  xpp::sys::MutexGuard<int> guard;
  int                       value;
};

xpp::Promise<void> held(bool branch) {
  if (branch) {
    // expect-note: declared here
    State state{counter.lock(), 0};
    // expect-error: 'state' may survive suspension
    co_await xpp::task::yield_now();
  } else {
    // expect-error: temporary may survive suspension
    State partial{counter.lock(), co_await xpp::resolve(1)};
  }
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn([]() -> xpp::Promise<void> {
    // expect-note: reached through call to 'held'
    co_await held(true);
  });
}
