// expect: borrowed capture
#define X_SIMULATION 1
#include <xpp/test/simulation.h>

void submit(xpp::test::Node node) {
  int local = 0;
  node.spawn_shared([&local] { ++local; });
}
