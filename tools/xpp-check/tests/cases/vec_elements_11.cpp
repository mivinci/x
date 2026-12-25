// expect: contains thread-bound xpp::Rc
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

void submit(xpp::Runtime &runtime, xpp::task::JoinSet<void> &jobs) {
  jobs.spawn_on(runtime, [](xpp::Vec<xpp::Rc<int>>) {}, xpp::Vec<xpp::Rc<int>>());
}
