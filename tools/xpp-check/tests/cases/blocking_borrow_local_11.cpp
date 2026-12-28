#include <xpp/io/async_fd.h>
#include <xpp/rc.h>
#include <xpp/task.h>

// expect-error: task parameter is a borrowed reference
void borrowed(const int &value) {
  (void)value;
}

void submit(xpp::Runtime &runtime, xpp::task::Scope group, int fd) {
  int count = 0;
  // expect-error: borrowed capture in a migratable task
  runtime.spawn_blocking([&count] { ++count; });
  xpp::task::spawn_blocking(borrowed, count);
  // expect-error: task argument contains thread-bound xpp::Rc
  xpp::spawn_blocking([](xpp::Rc<int>) {}, xpp::Rc<int>::make(7));
  // expect-error: task argument contains thread-bound xpp::io::AsyncFd
  group.spawn_blocking([](xpp::io::AsyncFd) {}, xpp::io::AsyncFd(fd, false));
}
