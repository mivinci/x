// expect: borrowed capture
#include <xpp/executor.h>

void submit(xpp::Runtime &runtime) {
  int count = 0;
  runtime.spawn([&count] { ++count; });
}
