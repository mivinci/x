// expect: borrowed capture
#include <xpp/executor.h>

void submit(xpp::Executor &executor) {
  int count = 0;
  executor.spawn([&count] {}).detach();
}
