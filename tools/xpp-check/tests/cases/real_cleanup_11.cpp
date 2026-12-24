#include <xpp/executor.h>

int destroyed;
struct Cleanup {
  int value;
  ~Cleanup() {
    // expect-error: access to unsynchronized global or thread_local 'destroyed'
    ++destroyed;
  }
};

void submit(xpp::Runtime &runtime) {
  // expect-note: submitted for migration here
  runtime.spawn([] { static_cast<void>(Cleanup{1}); });
}
