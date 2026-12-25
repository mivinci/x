// expect: borrowed capture
#include <xpp/runtime.h>

void submit(xpp::Runtime &runtime) {
  int count = 0;
  runtime.spawn([&count] { ++count; });
}
