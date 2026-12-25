// expect: contains shared writable handle xpp::Arc
#include <xpp/arc.h>
#include <xpp/runtime.h>

void submit(xpp::Runtime &runtime) {
  auto counter = xpp::Arc<int>::make(0);
  runtime.spawn([counter] { ++*counter; });
}
