// expect: task argument is a raw pointer
#include <xpp/runtime.h>

void take(int *) {}

void submit(xpp::Runtime &runtime) {
  int value = 0;
  runtime.spawn(take, &value);
}
