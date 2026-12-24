// expect: has unverified type xpp::net::TcpStream
#include "support.h"

namespace xpp {
namespace net {
struct TcpStream {
  int *shared;
};
} // namespace net
} // namespace xpp
void take(xpp::net::TcpStream) {}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(take, xpp::net::TcpStream{nullptr});
}
