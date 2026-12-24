#include <atomic>

#include <xpp/arc.h>
#include <xpp/executor.h>

int releases;
namespace xpp {
// expect-error: cannot verify user specialization of 'xpp::Arc::~Arc'
template <> Arc<std::atomic<int>>::~Arc() noexcept {
  ++releases;
}
} // namespace xpp

void submit(xpp::Runtime &runtime, xpp::Arc<std::atomic<int>> counter) {
  runtime.spawn([counter] { ++*counter; });
}
