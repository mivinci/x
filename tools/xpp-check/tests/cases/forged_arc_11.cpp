// expect: contains shared writable handle xpp::Arc
#include <atomic>

#include <xpp_check/annotations.h>

namespace xpp {
struct GlobalAllocator {};
template <class T, class A = GlobalAllocator> struct Arc {
  T *value;
};
} // namespace xpp
struct Runtime {
  template <class F, class... A> XPP_CHECK_MIGRATABLE_ENTRY void migrate(F &&, A &&...) {}
};
void take(xpp::Arc<std::atomic<int>>) {}

void submit(Runtime &runtime) {
  runtime.migrate(take, xpp::Arc<std::atomic<int>>{nullptr});
}
