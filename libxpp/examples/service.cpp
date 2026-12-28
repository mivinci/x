/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

// Two read replicas share one running slot and one waiting slot.
#include <cstdio>
#include <utility>

#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/test/runtime.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

namespace {

enum class LookupError {
  Unavailable
};

struct Replica {
  bool online;

  xpp::Promise<xpp::Result<int, LookupError>> operator()(int key) const {
    return xpp::after(2).then([this, key]() -> xpp::Result<int, LookupError> {
      if (!online) return xpp::err(LookupError::Unavailable);
      return xpp::ok(key * 10);
    });
  }
};

} // namespace

int main() {
  xpp::test::Runtime rt;
  xpp::Vec<Replica>  replicas;
  replicas.push(Replica{false});
  replicas.push(Replica{true});

  auto read = xpp::service(xpp::round_robin(std::move(replicas)))
                .concurrency_limit(1)
                .buffer(1)
                .timeout(20)
                .load_shed()
                .retry(2, 3, [](LookupError error) { return error == LookupError::Unavailable; });

  // The second read runs while the first backs off. The third finds a full FIFO.
  auto  replies = rt.block_on([&] { return xpp::all(read(1), read(2), read(3)); });
  auto &first   = xpp::get<0>(replies);
  auto &second  = xpp::get<1>(replies);
  auto &third   = xpp::get<2>(replies);
  if (!first || !second || third || third.unwrap_err().kind() != xpp::ServiceErrorKind::Overloaded)
    return 1;
  std::printf("key 1 = %d, key 2 = %d, key 3 overloaded\n", first.unwrap(), second.unwrap());
  return 0;
}
