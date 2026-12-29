/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "collections.xpp.h"

#include <cstdint>
#include <cstdio>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/enum.h>
#include <xpp/serde/error.h>
#include <xpp/serde/protobuf.h>
#include <xpp/string.h>
#include <xpp/vec.h>

using example::v1::Collections;
namespace pb = xpp::serde::protobuf;

// test_messages.py checks an independently constructed value and sends
// complete Python payloads through the generated reader and writer.
int main(int argc, char **) {
  Collections value;
  if (argc > 1) {
    using Selection = decltype(value.selection)::value_type;
    value.selection = Selection(xpp::InPlaceIndex<1>{}, 0);
    value.enabled   = false;
    value.counts.push({xpp::String::from_utf8("a").unwrap(), 1});
    value.counts.push({xpp::String::from_utf8("a").unwrap(), 2});
    value.items.push({-2, example::types::Scalars{}});
    value.flags.push({false, xpp::Bytes{}});
    value.states.push({UINT64_MAX, example::types::State::FAILED});
  } else {
    xpp::Vec<uint8_t> input;
    for (int c = std::getchar(); c != EOF; c = std::getchar())
      input.push(static_cast<uint8_t>(c));
    auto decoded = pb::decode<Collections>(xpp::Bytes::from(std::move(input)));
    if (!decoded) return decoded.unwrap_err().kind == xpp::serde::ErrorKind::InvalidValue ? 2 : 3;
    value = std::move(*decoded);
  }
  auto output = pb::encode(value);
  if (!output) return 4;
  if (output->empty()) return 0;
  return std::fwrite(output->data(), 1, output->len(), stdout) == output->len() ? 0 : 5;
}
