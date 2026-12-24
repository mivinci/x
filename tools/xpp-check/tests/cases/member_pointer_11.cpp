// expect: cannot verify the task body
#include "support.h"

struct Job {
  void run() {}
};

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(&Job::run, Job());
}
