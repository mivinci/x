// expect: unsynchronized global or thread_local 'destroyed'
#include "support.h"

int destroyed = 0;

struct Message {
  ~Message() {
    ++destroyed;
  }
};

void inspect(const Message &) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(inspect, Message{});
}
