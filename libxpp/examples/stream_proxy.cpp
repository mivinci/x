/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_stream_proxy upstream-port [port]  --  loopback GET and POST reverse proxy.

#include "server.h"

#include <utility>

#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/string.h>

namespace {

namespace http = xpp::http;
using Reply    = http::Result<http::Response>;

// Copy end-to-end metadata only. Each connection decides its own framing.
template <class Builder>
void copy_header(const http::HeaderMap &from, Builder &to, const char *name) {
  if (auto value = from.get(name)) {
    xpp::String key;
    key.push_str(name);
    to.header(std::move(key), value.unwrap());
  }
}

Reply downstream(Reply upstream) {
  if (upstream.is_err()) {
    auto status = upstream.unwrap_err().is_timeout() ? http::StatusCode::GatewayTimeout
                                                     : http::StatusCode::BadGateway;
    return Reply(xpp::ok, http::Response::builder().status(status).body());
  }
  auto &response = upstream.unwrap();
  auto  output   = http::Response::builder();
  output.status(response.status());
  for (auto name : {"Content-Type", "Content-Encoding", "Location", "Retry-After"})
    copy_header(response.headers(), output, name);
  return Reply(xpp::ok, output.body(response.into_body()));
}

xpp::Promise<Reply> forward(http::Client &client, http::Request request) {
#if XPP_HAS_COROUTINES
  co_return downstream(co_await client.send(std::move(request)));
#else
  return client.send(std::move(request)).then(downstream);
#endif
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3) return example::fail("usage: xpp_stream_proxy upstream-port [port]");
  auto upstream = example::port_number(argv[1]);
  if (upstream.is_err() || !upstream.unwrap())
    return example::fail("expected upstream port 1..65535");
  xpp::String base;
  base.push_str("http://127.0.0.1:");
  base.push_str(argv[1]);

  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  example::Shutdown stop;
  if (stop.install().is_err()) return example::fail("cannot register shutdown signals");
  auto built = http::Client::builder()
                 .redirect(0)
                 .error_for_status(false)
                 .no_proxy("127.0.0.1")
                 .timeout(30000)
                 .build();
  if (built.is_err()) return example::fail("cannot create upstream client");
  auto client   = std::move(built).unwrap();
  auto router   = http::Router().fallback([&](http::Request incoming) {
    auto method = incoming.method();
    if (method != http::Method::Get && method != http::Method::Post)
      return xpp::resolve(Reply(xpp::ok, http::Response::builder()
                                             .status(http::StatusCode::MethodNotAllowed)
                                             .header("Allow", "GET, POST")
                                             .body()));
    if (!incoming.url().starts_with("/"))
      return xpp::resolve(
        Reply(xpp::ok, http::Response::builder().status(http::StatusCode::BadRequest).body()));
    auto url = base;
    url.push_str(incoming.url());
    auto request = http::Request::builder();
    request.method(method).url(std::move(url));
    for (auto name : {"Accept", "Content-Type", "Content-Encoding"})
      copy_header(incoming.headers(), request, name);
    auto body     = method == http::Method::Post ? incoming.into_body() : http::Body::empty();
    auto outgoing = request.body(std::move(body));
    if (outgoing.is_err()) return xpp::resolve(Reply(xpp::err, std::move(outgoing).unwrap_err()));
    return forward(client, std::move(outgoing).unwrap());
  });
  auto listener = example::listen(argc == 3 ? argv[2] : "0");
  if (listener.is_err()) return example::fail(listener.unwrap_err().message());
  auto result = http::serve(std::move(listener).unwrap(), std::move(router), stop.wait()).await();
  if (result.is_err()) return example::fail("proxy stopped with an error");
  return 0;
}
