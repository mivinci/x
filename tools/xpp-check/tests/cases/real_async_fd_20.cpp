#include <xpp/io/async_fd.h>
#include <xpp/task.h>

xpp::Promise<void> use_fd(int fd) {
  xpp::io::AsyncFd registration(fd, true);
  // expect-error: 'registration' may survive suspension
  co_await xpp::task::yield_now();
}

void submit(xpp::Runtime &runtime) {
  // expect-note: submitted for migration here
  runtime.spawn(use_fd, 7);
}
