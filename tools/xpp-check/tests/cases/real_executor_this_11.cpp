// expect: borrowed capture
#include <xpp/runtime/executor.h>

struct Service {
  int  hits;
  void start(const xpp::Executor &executor) {
    executor.spawn([this] { ++hits; });
  }
};
