/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/os_string.h>

namespace {

static_assert(std::is_trivially_copyable<xpp::OsStr>::value, "OsStr borrows");
static_assert(std::is_nothrow_move_constructible<xpp::OsString>::value, "OsString owns");

TEST(OsStringTest, LengthDelimitedInputPreservesInteriorNulAndStorage) {
  xpp::OsChar units[] = {'a', 0, 'b', 0};
  xpp::OsStr  view(units, 3);
  EXPECT_EQ(view.len(), 3u);
  EXPECT_TRUE(view.contains_nul());
  EXPECT_EQ(xpp::OsStr(units).len(), 1u);
  EXPECT_EQ(view.as_native().data(), units);
  auto owned = view.to_owned();
  auto copy  = owned;
  EXPECT_NE(copy.as_native().data(), owned.as_native().data());
  EXPECT_NE(copy.as_native().data(), units);
  units[0] = 'c';
  EXPECT_EQ(copy.as_native()[0], 'a');
  auto storage = owned.as_native().data();
  auto moved   = std::move(owned);
  EXPECT_TRUE(owned.empty());
  EXPECT_EQ(moved.as_native().data(), storage);
  EXPECT_EQ(copy, moved);
  auto native = std::move(moved).into_native();
  EXPECT_EQ(native.data(), storage);
  EXPECT_EQ(native[1], 0);
  EXPECT_EQ(native[2], 'b');
}

TEST(OsStringTest, UnicodeAndEmptyRoundTrip) {
  const char raw[]  = "a\0雪\U0001F980";
  auto       text   = xpp::String::from_utf8(raw, sizeof(raw) - 1).unwrap();
  auto       native = xpp::OsString::from_string(text);
  EXPECT_EQ(native.to_string().unwrap(), text);
  EXPECT_EQ(native.to_string_lossy(), text);
#ifdef _WIN32
  EXPECT_EQ(native.len(), 5u);
  EXPECT_EQ(native.as_native()[3], 0xd83e);
  EXPECT_EQ(native.as_native()[4], 0xdd80);
#else
  EXPECT_EQ(native.len(), text.len());
#endif
  native.push(native.as_os_str());
  EXPECT_EQ(native.to_string().unwrap(), text.repeat(2));
  auto empty = xpp::OsStr().to_owned();
  EXPECT_TRUE(empty.empty());
  EXPECT_TRUE(empty.to_string().unwrap().empty());
  EXPECT_FALSE(empty.as_os_str().contains_nul());
}

TEST(OsStringTest, NativeInputSurvivesFailedUnicodeConversion) {
#ifdef _WIN32
  const xpp::OsChar units[] = {0xdc00, 'a', 0xd800};
#else
  const xpp::OsChar units[] = {'\xff', 'a', '\xfe'};
#endif
  auto input = xpp::OsStr(units, 3);
  auto owned = input.to_owned();
  EXPECT_FALSE(owned.to_string());
  EXPECT_EQ(owned.to_string_lossy(), "\uFFFDa\uFFFD");
  EXPECT_EQ(owned.as_os_str(), input);
}

} // namespace
