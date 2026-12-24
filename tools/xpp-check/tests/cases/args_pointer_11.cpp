// expect: task argument is a raw pointer
#include <xpp/executor.h>

void take(int *) {}

void submit(xpp::Runtime &runtime) {
  int value = 0;
  runtime.spawn(take, &value);
}
