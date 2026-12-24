// expect: shared writable handle xpp::Arc
#include "support.h"

#include <xpp/arc.h>

void submit(demo::Runtime &runtime) {
  auto shared = xpp::Arc<int>::make(0);
  runtime.spawn_migratable([shared] {});
}
