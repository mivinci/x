#include <xpp/task/work_pool.h>

void submit(xpp::WorkPool &pool) {
  int value = 42;
  // expect-error: borrowed capture in a migratable task
  auto job = pool.submit([&value] { return value; });
}
