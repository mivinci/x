#include <xpp/task.h>

int  shared;
void take(int, int *) {}

void submit(xpp::Runtime &runtime) {
  runtime.spawn([] {
    int n = 1;
    // expect-error: borrowed capture in a migratable task
    xpp::task::spawn([&n] { ++n; });
    // expect-error: task argument is a raw pointer
    xpp::task::spawn(take, 0, &n).detach();
    // expect-error: access to unsynchronized global or thread_local 'shared'
    return xpp::task::spawn([] { return ++shared; }).join();
  });
}
