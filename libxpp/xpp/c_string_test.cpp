/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/c_string.h>

namespace {

static_assert(std::is_trivially_copyable<xpp::CStr>::value, "CStr must stay a view");
static_assert(std::is_trivially_copyable<xpp::Str>::value, "Str must stay a view");
static_assert(std::is_nothrow_move_constructible<xpp::CString>::value, "moves transfer storage");

TEST(CStringTest, ValidatesBothEndsOfBoundedInput) {
  const char payload[] = {'a', 'b', 'c'};
  auto       owned     = xpp::CString::from_bytes(payload, sizeof(payload));
  ASSERT_TRUE(owned);
  EXPECT_EQ(owned->len(), 3u);
  EXPECT_STREQ(owned->c_str(), "abc");
  auto missing = xpp::CStr::from_bytes_with_nul(payload, sizeof(payload));
  ASSERT_FALSE(missing);
  EXPECT_EQ(missing.unwrap_err().kind, xpp::NulError::Kind::MissingTerminator);
  EXPECT_EQ(missing.unwrap_err().position, 3u);
  EXPECT_FALSE(xpp::CStr::from_bytes_with_nul(nullptr, 0));
  EXPECT_TRUE(xpp::CStr::from_bytes_with_nul("", 1));
  EXPECT_TRUE(xpp::CString::from_bytes(nullptr, 0));

  const char hidden[] = "a\0b";
  auto       invalid  = xpp::CStr::from_bytes_with_nul(hidden, sizeof(hidden));
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.unwrap_err().kind, xpp::NulError::Kind::InteriorNul);
  EXPECT_EQ(invalid.unwrap_err().position, 1u);
  auto text = xpp::String::from_utf8(hidden, 3).unwrap();
  EXPECT_EQ(text.as_str().len(), 3u);
  auto c = xpp::CString::from_string(text);
  ASSERT_FALSE(c);
  EXPECT_EQ(c.unwrap_err().position, 1u);
  EXPECT_FALSE(xpp::CString::from_bytes("abc", 4));
  EXPECT_EQ(xpp::CStr(hidden).len(), 1u);
}

TEST(CStringTest, ViewBorrowsAndOwnerCopiesNonUtf8) {
  char raw[]    = "a\xff";
  auto borrowed = xpp::CStr::from_bytes_with_nul(raw, sizeof(raw));
  ASSERT_TRUE(borrowed);
  EXPECT_EQ(borrowed->c_str(), raw);
  EXPECT_EQ(borrowed->as_bytes_with_nul().size(), 3u);
  EXPECT_EQ(borrowed->as_bytes_with_nul().back(), 0);
  EXPECT_FALSE(borrowed->to_str());
  auto copy = borrowed->to_owned();
  EXPECT_NE(copy.c_str(), raw);
  EXPECT_EQ(copy.as_c_str(), *borrowed);
  raw[0] = 'z';
  EXPECT_EQ(copy.as_bytes()[0], 'a');
  EXPECT_EQ(copy.as_bytes()[1], 0xff);
  EXPECT_FALSE(copy.to_str());
}

TEST(CStringTest, CopiesAndMovesPreserveTerminatorAndBorrowedText) {
  xpp::CString owner("雪");
  auto         copy = owner;
  EXPECT_NE(owner.c_str(), copy.c_str());
  auto view = owner.to_str();
  ASSERT_TRUE(view);
  EXPECT_EQ(view.unwrap().as_bytes().data(), owner.as_bytes().data());
  EXPECT_EQ(view.unwrap().char_len(), 1u);
  EXPECT_EQ(view.unwrap().to_string(), "雪");
  const auto *ptr   = owner.c_str();
  auto        moved = std::move(owner);
  EXPECT_EQ(moved.c_str(), ptr);
  EXPECT_EQ(moved, copy);
  EXPECT_TRUE(owner.empty());
  EXPECT_STREQ(owner.c_str(), "");
  EXPECT_STREQ(xpp::CStr().c_str(), "");
  EXPECT_TRUE(owner.to_str());
  EXPECT_EQ(owner.as_c_str().as_bytes_with_nul().size(), 1u);
}

TEST(CStringTest, BorrowedUtf8ChecksBoundariesWithoutCopying) {
  auto text = xpp::String::from_utf8("x雪").unwrap();
  auto view = xpp::Str::from_utf8(text.as_bytes());
  ASSERT_TRUE(view);
  EXPECT_EQ(*view, text.as_str());
  EXPECT_EQ(view->chars().count(), 2u);
  EXPECT_EQ(view->as_bytes().data(), text.as_bytes().data());
  auto short_input = xpp::Str::from_utf8("x\xe9", 2);
  ASSERT_FALSE(short_input);
  EXPECT_EQ(short_input.unwrap_err(), 1u);
}

} // namespace
