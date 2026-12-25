// expect: pass
#include <atomic>
#include <string>

#include <xpp/arc.h>
#include <xpp/runtime.h>
#include <xpp/string.h>
#include <xpp/task/join_set.h>
#include <xpp/vec.h>

int twice_of_one() {
  return 2;
}

void submit(xpp::Runtime &runtime) {
  auto        counter = xpp::Arc<std::atomic<long>>::make(0);
  std::string name("job");
  const int   step = 2;
  runtime.spawn([counter, step] { counter->fetch_add(step); });
  runtime.spawn([counter] { ++*counter; });
  runtime.executor().spawn([name] { return xpp::resolve(name); });
  runtime.spawn(twice_of_one);
  xpp::task::JoinSet<size_t> jobs;
  jobs.spawn_on(
    runtime,
    [](xpp::Vec<xpp::String> words) { return words.empty() ? size_t{0} : words[0].char_len(); },
    xpp::Vec<xpp::String>());
}
