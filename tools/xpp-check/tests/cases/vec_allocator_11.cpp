// expect: has unverified type xpp::Vec
#include <xpp/executor.h>
#include <xpp/vec.h>

struct Allocator : xpp::GlobalAllocator {};

void submit(xpp::Runtime &runtime) {
  runtime.spawn([](xpp::Vec<int, Allocator>) {}, xpp::Vec<int, Allocator>());
}
