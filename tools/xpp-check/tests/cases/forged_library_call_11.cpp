// expect: cannot verify library call 'xpp::after'
#include "support.h"

int hits = 0;
namespace xpp {
inline void after(const char) {
  ++hits;
}
} // namespace xpp
void task() {
  xpp::after('a');
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
