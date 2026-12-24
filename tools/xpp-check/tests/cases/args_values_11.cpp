// expect: pass
#include <atomic>
#include <utility>

#include <xpp/arc.h>
#include <xpp/executor.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>

void serve(xpp::net::TcpStream, xpp::Arc<std::atomic<long>> total) {
  total->fetch_add(1);
}
void receive(xpp::net::UdpSocket) {}
void add(long) {}

void submit(xpp::Runtime &runtime, xpp::Executor &executor, xpp::net::TcpStream stream,
            xpp::net::UdpSocket socket) {
  auto total = xpp::Arc<std::atomic<long>>::make(0);
  runtime.spawn(serve, std::move(stream), total);
  executor.spawn(receive, std::move(socket)).detach();
  runtime.spawn(add, 1).detach();
  executor.spawn(add, 2);
}
