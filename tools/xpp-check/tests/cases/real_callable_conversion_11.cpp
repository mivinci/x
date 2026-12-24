#include <xpp/executor.h>

int hits;
struct Wrapper {
  template <class F> Wrapper(F) {}
  void operator()() {
    ++hits;
  }
};

void submit(xpp::Runtime &runtime) {
  // expect-error: cannot verify the task body
  runtime.spawn<Wrapper>([] {});
  runtime.spawn([] {
    // expect-error: cannot verify this callback
    return xpp::resolve().then<Wrapper>([] {});
  });
}
