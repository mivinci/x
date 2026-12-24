/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// xpp_stream_proxy upstream-port [port]  --  loopback GET and POST reverse proxy.

#include "server.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/cli.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

namespace {

struct Args : xpp::cli::Parser<Args> {
  uint16_t upstream = 0;
  uint16_t port     = 0;

  static void cli(Command &cmd) {
    cmd.arg("UPSTREAM", &Args::upstream)
      .positional()
      .min(1)
      .max_digits(5)
      .help("Port of the upstream server on 127.0.0.1");
    cmd.arg("PORT", &Args::port)
      .positional()
      .optional()
      .max_digits(5)
      .help("Proxy port (default: let the OS choose)");
  }
};

// Copy end-to-end metadata only. Each connection decides its own framing.
template <class Builder>
void copy_header(const xpp::http::HeaderMap &from, Builder &to, const char *name) {
  if (auto value = from.get(name)) {
    xpp::String key;
    key.push_str(name);
    to.header(std::move(key), value.unwrap());
  }
}

xpp::http::Result<xpp::http::Response> downstream(xpp::http::Result<xpp::http::Response> upstream) {
  if (upstream.is_err()) {
    auto status = upstream.unwrap_err().is_timeout() ? xpp::http::StatusCode::GatewayTimeout
                                                     : xpp::http::StatusCode::BadGateway;
    return xpp::ok(xpp::http::Response::builder().status(status).body());
  }
  auto &response = upstream.unwrap();
  auto  output   = xpp::http::Response::builder();
  output.status(response.status());
  for (auto name : {"Content-Type", "Content-Encoding", "Location", "Retry-After"})
    copy_header(response.headers(), output, name);
  return xpp::ok(output.body(response.into_body()));
}

xpp::Promise<xpp::http::Result<xpp::http::Response>> forward(xpp::http::Client &client,
                                                             xpp::http::Request request) {
#if XPP_HAS_COROUTINES
  co_return downstream(co_await client.send(std::move(request)));
#else
  return client.send(std::move(request)).then(downstream);
#endif
}

xpp::http::Router proxy(const xpp::Rc<xpp::http::Client> &client, uint16_t upstream) {
  char prefix[sizeof("http://127.0.0.1:65535")];
  std::snprintf(prefix, sizeof(prefix), "http://127.0.0.1:%u", static_cast<unsigned>(upstream));
  auto origin = xpp::String::from_utf8(prefix).unwrap();
  return xpp::http::Router().fallback([client, origin](xpp::http::Request incoming) {
    auto method = incoming.method();
    if (method != xpp::http::Method::Get && method != xpp::http::Method::Post) {
      auto reply = xpp::http::Response::builder()
                     .status(xpp::http::StatusCode::MethodNotAllowed)
                     .header("Allow", "GET, POST")
                     .body();
      return xpp::resolve<xpp::http::Result<xpp::http::Response>>(xpp::ok(std::move(reply)));
    }
    if (!incoming.url().starts_with("/")) {
      auto reply = xpp::http::Response::builder().status(xpp::http::StatusCode::BadRequest).body();
      return xpp::resolve<xpp::http::Result<xpp::http::Response>>(xpp::ok(std::move(reply)));
    }
    xpp::String url;
    url.reserve(origin.len() + incoming.url().len());
    url.push_str(origin);
    url.push_str(incoming.url());
    auto request = xpp::http::Request::builder();
    request.method(method).url(std::move(url));
    for (auto name : {"Accept", "Content-Type", "Content-Encoding"})
      copy_header(incoming.headers(), request, name);
    auto body = method == xpp::http::Method::Post ? incoming.into_body() : xpp::http::Body::empty();
    auto outgoing = request.body(std::move(body));
    if (outgoing.is_err())
      return xpp::resolve<xpp::http::Result<xpp::http::Response>>(
        xpp::err(std::move(outgoing).unwrap_err()));
    return forward(*client, std::move(outgoing).unwrap());
  });
}

xpp::Promise<int> run(uint16_t upstream, uint16_t port) {
  auto stop = xpp::Rc<example::Shutdown>::make();
  if (!stop->install()) return xpp::resolve(example::fail("cannot register shutdown signals"));
  auto built = xpp::http::Client::builder()
                 .redirect(0)
                 .error_for_status(false)
                 .no_proxy("127.0.0.1")
                 .timeout(30000)
                 .build();
  if (!built) return xpp::resolve(example::fail("cannot create upstream client"));
  // The router and its in-flight requests share one client on this loop.
  auto client = xpp::Rc<xpp::http::Client>::make(std::move(built).unwrap());
  return example::listen(port).then(
    [stop, client, upstream](xpp::io::Result<xpp::net::TcpListener> listener) {
      if (!listener) return xpp::resolve(example::fail(listener.unwrap_err().message()));
      auto service = xpp::http::serve(std::move(listener).unwrap(), proxy(client, upstream),
                                      stop->signal.cancelled())
                       .then([](xpp::http::Result<void> result) {
                         return result ? 0 : example::fail("proxy stopped with an error");
                       });
      return stop->drain(std::move(service), "Closing unfinished requests after shutdown timeout");
    });
}

} // namespace

int main(int argc, char **argv) {
  auto args = Args::parse(argc, argv);
  if (!args) return args.unwrap_err().report();
  xpp::Runtime runtime;
  return runtime.block_on(run, args->upstream, args->port);
}
