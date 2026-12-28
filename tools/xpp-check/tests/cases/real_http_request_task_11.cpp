#include <xpp/http/request.h>
#include <xpp/runtime.h>

void takes_request(xpp::http::Request) {}

void submit(xpp::Runtime &runtime) {
  // expect-error: task argument has unverified type xpp::http::Request
  runtime.spawn(takes_request, xpp::http::Request());
}
