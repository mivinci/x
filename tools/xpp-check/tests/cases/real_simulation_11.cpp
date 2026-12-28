// expect: pass
#define X_SIMULATION 1
#include <xpp/test/simulation.h>

void submit(xpp::test::Node node) {
  node.spawn([] { return 1; });
  node.spawn_shared([](int value) { return value + 1; }, 2);
}
