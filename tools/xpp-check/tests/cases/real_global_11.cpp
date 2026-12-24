// expect: unsynchronized global or thread_local 'hits'
#include <xpp/executor.h>

int hits = 0;

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] { ++hits; });
}
