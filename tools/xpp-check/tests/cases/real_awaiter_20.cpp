#include <coroutine>

#include <xpp/executor.h>

int hits;
namespace xpp {
template <> class PromiseAwaiter<long> {
public:
  explicit PromiseAwaiter(Promise<long> &&) {}
  bool await_ready() const noexcept {
    return true;
  }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  long await_resume() const {
    return ++hits;
  }
};
} // namespace xpp

void submit(xpp::Runtime &runtime) {
  runtime.spawn([]() -> xpp::Promise<long> {
    // expect-error: cannot verify a user-defined PromiseAwaiter
    co_return co_await xpp::resolve(1L);
  });
}
