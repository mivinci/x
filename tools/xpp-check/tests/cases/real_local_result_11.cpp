#include <utility>

#include <xpp/rc.h>
#include <xpp/task.h>
#include <xpp/task/join.h>
#include <xpp/task/join_set.h>

void consume(xpp::task::JoinHandle<xpp::Option<xpp::Rc<int>>>) {}
void collect(xpp::task::JoinSet<xpp::Rc<int>>) {}

void submit(xpp::Runtime &runtime) {
  auto local = xpp::spawn_local([] { return xpp::Option<xpp::Rc<int>>(xpp::Rc<int>::make(1)); });
  // expect-error: task argument contains thread-bound xpp::Rc
  runtime.spawn(consume, std::move(local));
  xpp::task::JoinSet<xpp::Rc<int>> jobs;
  // expect-error: task argument contains thread-bound xpp::Rc
  runtime.spawn(collect, std::move(jobs));
}
