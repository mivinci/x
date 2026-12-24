// expect: is a borrowed reference
#include "support.h"

#include <utility>

#include <xpp/net/tcp.h>

xpp::Promise<void> task(xpp::net::TcpStream &stream) {
  co_await xpp::after(1);
}

void submit(demo::Runtime &runtime, xpp::net::TcpStream stream) {
  runtime.spawn_migratable(task, stream);
}
