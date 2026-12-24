#include "owned_tasks.h"

xpp::Promise<xpp::io::Result<size_t>> start(xpp::net::TcpStream stream) {
  char data[8] = {};
  // expect-error: socket buffer requires a direct co_await
  return stream.read(data, sizeof(data));
}

// expect-error: task parameter is a borrowed reference
void borrow(xpp::net::UdpSocket &&socket) {
  socket.close();
}

void submit(xpp::Runtime &runtime, xpp::net::TcpStream stream, xpp::net::UdpSocket socket) {
  runtime.spawn(start, std::move(stream));
  runtime.spawn(borrow, std::move(socket)).detach();
}
