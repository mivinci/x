#include <utility>

#include <xpp/io/async_fd.h>
#include <xpp/runtime.h>

void take(int, xpp::io::AsyncFd) {}

void submit(xpp::Runtime &runtime, int fd) {
  // expect-error: task argument contains thread-bound xpp::io::AsyncFd
  runtime.spawn(take, 1, xpp::io::AsyncFd(fd, false));
  // expect-error: task argument contains thread-bound xpp::io::AsyncFd
  runtime.spawn(take, 2, xpp::io::AsyncFd(fd, true)).detach();
}
