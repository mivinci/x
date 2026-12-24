#include "owned_tasks.h"

xpp::Promise<void> receive(xpp::net::UdpSocket socket) {
  char data[4] = {};
  // expect-error: socket buffer requires a direct co_await
  co_await socket.recv(data, sizeof(data) + 1);
  // expect-error: socket buffer requires a direct co_await
  auto pending = socket.recv(data, sizeof(data));
  co_await std::move(pending);
}

void submit(xpp::Runtime &runtime, xpp::net::UdpSocket socket, xpp::net::TcpStream stream) {
  runtime.spawn(receive, std::move(socket));
  runtime.spawn([stream = std::move(stream)]() mutable -> xpp::Promise<void> {
    // expect-error: cannot verify library call 'xpp::net::TcpStream::fd'
    int fd = stream.fd();
    co_await xpp::task::yield_now();
    (void)fd;
  });
}
