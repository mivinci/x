// expect: borrowed capture
#include <xpp/runtime.h>

template <class R> void submit_to(R &runtime) {
  int count = 0;
  runtime.spawn([&count] {});
}

void submit(xpp::Runtime &runtime) {
  submit_to(runtime);
}
