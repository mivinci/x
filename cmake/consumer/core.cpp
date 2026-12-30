/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>

#include <xpp/core.h>

#ifdef TEST_SERDE
#include <xpp/serde/bin.h>
#include <xpp/serde/protobuf.h>
#endif

int main() {
  xpp::HashMap<int, int> counts;
  xpp::TreeMap<int, int> ordered;
  xpp::FlatMap<int, int> small;
  xpp::HashSet<int>      seen;
  xpp::TreeSet<int>      keys;
  xpp::FlatSet<int>      ids;
  const int              input[] = {2, 1, 2};
  for (int key : input) {
    ++counts.entry(key).or_insert(0);
    if (seen.insert(key)) {
      keys.insert(key);
      ids.insert(key);
    }
  }
  for (auto entry : counts)
    ordered.insert(entry.first, entry.second);
  for (auto entry : ordered.range(1, 3))
    small.insert(entry.first, entry.second);
  const auto twice = small.find(2);
  if (seen.len() != 2 || keys.len() != 2 || ids.len() != 2 || small.len() != 2 ||
      twice == small.end() || twice->second != 2)
    return 4;

  xpp::Vec<int32_t> values;
  values.push(42);
#ifdef TEST_SERDE
  xpp::serde::bin::Serializer encoder;
  if (!xpp::serde::serialize(values, encoder)) return 1;
  auto bytes = encoder.into_buffer();
  XPP_IF_OK(reader, xpp::serde::bin::Deserializer::from_bytes(bytes)) {
    XPP_IF_OK(decoded, xpp::serde::deserialize<xpp::Vec<int32_t>>(*reader)) {
      return decoded->len() == 1 && (*decoded)[0] == 42 ? 0 : 2;
    }
  }
#else
  XPP_IF_SOME(value, values.pop()) {
    return *value == 42 ? 0 : 1;
  }
#endif
  return 3;
}
