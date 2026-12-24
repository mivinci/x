// expect: unsynchronized global or thread_local 'hits'
#include "support.h"

int hits = 0;
struct Plain {
  static void touch() {}
};
struct Writing {
  static void touch() {
    ++hits;
  }
};
template <class T> void task_of() {
  T::touch();
}
// Both instantiations name the same specialization of the entry.
template <class T> void submit_one(demo::Runtime &runtime) {
  runtime.spawn_migratable(task_of<T>);
}

void submit(demo::Runtime &runtime) {
  submit_one<Plain>(runtime);
  submit_one<Writing>(runtime);
}
