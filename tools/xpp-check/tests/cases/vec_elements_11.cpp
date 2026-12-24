// expect: contains thread-bound xpp::Rc
#include <xpp/join_set.h>
#include <xpp/rc.h>
#include <xpp/vec.h>

void submit(xpp::Runtime &runtime, xpp::JoinSet<void> &jobs) {
  jobs.spawn_on(runtime, [](xpp::Vec<xpp::Rc<int>>) {}, xpp::Vec<xpp::Rc<int>>());
}
