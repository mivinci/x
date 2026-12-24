#include <xpp/task.h>

int                shared;
xpp::Promise<void> update() {
  // expect-error: access to unsynchronized global or thread_local 'shared'
  co_return static_cast<void>(++shared);
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(update);
}
