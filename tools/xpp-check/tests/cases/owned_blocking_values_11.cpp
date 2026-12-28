// expect: pass
#include <atomic>
#include <utility>

#include <xpp/arc.h>
#include <xpp/string.h>
#include <xpp/task.h>
#include <xpp/vec.h>

void first_task(xpp::Arc<std::atomic<long>>, xpp::String) {}

int second_task(int step) {
  return step + 1;
}

void submit(xpp::Runtime &runtime, xpp::task::Scope group) {
  auto          total = xpp::Arc<std::atomic<long>>::make(0);
  xpp::String   label;
  xpp::Vec<int> values;
  values.push(4);
  runtime.spawn_blocking(first_task, total, std::move(label));
  xpp::task::spawn_blocking(second_task, 2);
  xpp::spawn_blocking([](xpp::String text) { return text.char_len(); }, xpp::String());
  group.spawn_blocking([total, values] { return total->fetch_add(values[0]); });
}
