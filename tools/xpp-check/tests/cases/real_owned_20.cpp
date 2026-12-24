// expect: pass
#include "owned_tasks.h"

xpp::sys::Mutex<int> next_id(0);

xpp::Promise<int> read_one(xpp::net::TcpStream stream, checked::Counter count) {
  char data[8] = {};
  auto ready   = co_await stream.readable();
  if (ready.is_err()) co_return -1;
  auto result = co_await stream.read(data, sizeof(data));
  if (!result) co_return -1;
  co_await stream.write(data, 1);
  auto child = xpp::task::spawn([](checked::Counter total, int n) { return total->fetch_add(n); },
                                count, static_cast<int>(result.unwrap()));
  co_return co_await child.join();
}

void submit(xpp::Runtime &runtime, xpp::net::TcpStream stream, xpp::net::UdpSocket socket,
            checked::Counter count) {
  runtime.spawn(checked::receive, std::move(socket), count);
  runtime.spawn(read_one, std::move(stream), count).detach();
  runtime.spawn([count]() -> xpp::Promise<void> {
    {
      auto guard = next_id.lock();
      ++*guard;
    }
    {
      auto ready = xpp::task::yield_now();
      co_await std::move(ready);
    }
    ++*count;
    co_await xpp::resolve(2).then([count](int n) -> xpp::Promise<void> {
      co_await xpp::task::consume_budget();
      count->fetch_add(n);
    });
  });
}
