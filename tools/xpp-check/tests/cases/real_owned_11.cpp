// expect: pass
#include "owned_tasks.h"

void submit(xpp::Runtime &runtime, xpp::net::TcpStream stream, xpp::net::UdpSocket socket,
            const checked::Counter &total) {
  runtime.spawn(checked::relay, std::move(stream), total, 2);
  runtime
    .spawn(
      [total](xpp::net::UdpSocket owned) {
        if (owned.is_open()) ++*total;
        owned.close();
        return xpp::task::spawn([total] { return total->load(); }).join();
      },
      std::move(socket))
    .detach();
}
