#pragma once

#include <atomic>
#include <utility>

#include <xpp/arc.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/task.h>

namespace checked {

using Counter = xpp::Arc<std::atomic<int>>;

inline xpp::Promise<xpp::net::TcpStream> relay(xpp::net::TcpStream stream, Counter total,
                                               int step) {
  return xpp::resolve(std::move(stream))
    .then([total, step](xpp::net::TcpStream owned) -> xpp::net::TcpStream {
      if (owned.is_open()) total->fetch_add(step);
      return owned;
    });
}

#if XPP_HAS_COROUTINES
inline xpp::Promise<int> receive(xpp::net::UdpSocket socket, Counter started) {
  char byte = 0;
  // The pinned child can run only after the current poll releases its worker.
  xpp::task::spawn_local([started] { started->fetch_add(1); }).detach();
  auto result = co_await socket.recv(&byte, 1);
  socket.close();
  if (result.is_err() || result.unwrap() != 1) co_return -1;
  co_return byte;
}
#endif

} // namespace checked
