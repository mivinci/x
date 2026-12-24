// expect: borrowed capture
#include <xpp/promise.h>

namespace plain {
struct Runtime {
  template <class F> void migrate(F &&) {}
};
} // namespace plain

void submit(plain::Runtime &runtime) {
  int count = 0;
  runtime.migrate([&count] {});
}
