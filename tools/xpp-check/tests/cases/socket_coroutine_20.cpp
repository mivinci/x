// expect: pass
#include "support.h"

#include <utility>

#include <xpp/executor.h>
#include <xpp/net/tcp.h>
#include <xpp_check/annotations.h>

xpp::Promise<xpp::net::TcpStream> relay(xpp::net::TcpStream stream) {
  co_await xpp::after(1);
  co_return std::move(stream);
}

void submit(demo::Runtime &runtime, xpp::Runtime &real, xpp::net::TcpStream first,
            xpp::net::TcpStream second) {
  runtime.spawn_migratable(relay, std::move(first));
  real.spawn([stream = std::move(second)]() mutable { return std::move(stream); });
}
