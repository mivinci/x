// expect: cannot verify library call 'xpp::net::TcpStream::try_write'
#include "support.h"

#include <utility>

#include <xpp/net/tcp.h>

void task(xpp::net::TcpStream stream) {
  stream.try_write("x", 1);
}

void submit(demo::Runtime &runtime, xpp::net::TcpStream stream) {
  runtime.spawn_migratable(task, std::move(stream));
}
