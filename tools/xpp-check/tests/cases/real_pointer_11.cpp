#include <atomic>
#include <cstdint>

#include <xpp/arc.h>
#include <xpp/executor.h>

xpp::sys::Mutex<int> counter(0);

struct View {
  int &value;
};

void submit(xpp::Runtime &runtime, xpp::Arc<std::atomic<int *>> shared, std::uintptr_t address) {
  // expect-error: task argument contains shared writable handle xpp::Arc
  runtime.spawn([](int, xpp::Arc<std::atomic<int *>>) {}, 1, shared);
  runtime.spawn([address] {
    // expect-error: cannot verify a raw pointer dereference
    ++*reinterpret_cast<int *>(address);
  });
  runtime.spawn([] {
    // expect-error: cannot verify local borrow 'alias'
    int &alias = *counter.lock();
    ++alias;
  });
  runtime.spawn([] {
    View view{*counter.lock()};
    // expect-error: cannot verify access through borrowed field 'value'
    ++view.value;
  });
}
