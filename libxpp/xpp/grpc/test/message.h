/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_TEST_MESSAGE_H
#define XPP_GRPC_TEST_MESSAGE_H

#include <cstdint>

#include <xpp/bytes.h>
#include <xpp/serde/protobuf.h>

namespace xpp {
namespace grpc {
namespace test {

struct Message {
  Bytes data;
};

} // namespace test
} // namespace grpc

namespace serde {
namespace protobuf {

template <> struct Codec<grpc::test::Message> {
  static bool write(_::Writer &out, const grpc::test::Message &value) {
    return out.field(10, value.data, _::Delimited{});
  }

  static bool read(_::Reader &in, uint32_t key, grpc::test::Message &value) {
    return key == 10 ? in.field(value.data, _::Delimited{}) : in.skip(key);
  }
};

} // namespace protobuf
} // namespace serde
} // namespace xpp

#endif // XPP_GRPC_TEST_MESSAGE_H
