// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;
namespace app {
struct Worker {
  void run() {
    ++hits;
  }
};
} // namespace app

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable([] { app::Worker().run(); });
}
