/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_SHORT_H
#define XPP_TEST_SHORT_H

#include <xpp/test/prefixed.h>

// Test declarations and assertions must always refer to the same runner.
#if defined(TEST) || defined(TEST_F) || defined(TEST_P) || defined(INSTANTIATE_TEST_SUITE_P) ||   \
  defined(TYPED_TEST_SUITE) || defined(TYPED_TEST) || defined(EXPECT) || defined(REQUIRE) ||      \
  defined(SKIP) || defined(FAIL) || defined(ADD_FAILURE) || defined(SUCCEED) ||                   \
  defined(SCOPED_TRACE) || defined(ASSERT_NO_FATAL_FAILURE) || defined(EXPECT_EXIT) ||            \
  defined(EXPECT_DEATH) || defined(EXPECT_TRUE) || defined(EXPECT_FALSE) || defined(EXPECT_EQ) || \
  defined(EXPECT_NE) || defined(EXPECT_LT) || defined(EXPECT_LE) || defined(EXPECT_GT) ||         \
  defined(EXPECT_GE) || defined(EXPECT_STREQ) || defined(EXPECT_STRNE) ||                         \
  defined(EXPECT_FLOAT_EQ) || defined(EXPECT_DOUBLE_EQ) || defined(EXPECT_THROW) ||               \
  defined(EXPECT_NO_THROW) || defined(ASSERT_TRUE) || defined(ASSERT_FALSE) ||                    \
  defined(ASSERT_EQ) || defined(ASSERT_NE) || defined(ASSERT_LT) || defined(ASSERT_LE) ||         \
  defined(ASSERT_GT) || defined(ASSERT_GE) || defined(ASSERT_STREQ) || defined(ASSERT_STRNE) ||   \
  defined(ASSERT_FLOAT_EQ) || defined(ASSERT_DOUBLE_EQ) || defined(ASSERT_THROW) ||               \
  defined(ASSERT_NO_THROW)
#error "Test macro already defined. Include <xpp/test/prefixed.h> for XPP_ names only."
#else
#define TEST(...)                     XPP_TEST(__VA_ARGS__)
#define TEST_F(...)                   XPP_TEST_F(__VA_ARGS__)
#define TEST_P(...)                   XPP_TEST_P(__VA_ARGS__)
#define INSTANTIATE_TEST_SUITE_P(...) XPP_INSTANTIATE_TEST_SUITE_P(__VA_ARGS__)
#define TYPED_TEST_SUITE(...)         XPP_TYPED_TEST_SUITE(__VA_ARGS__)
#define TYPED_TEST(...)               XPP_TYPED_TEST(__VA_ARGS__)
#define EXPECT(...)                   XPP_EXPECT(__VA_ARGS__)
#define REQUIRE(...)                  XPP_REQUIRE(__VA_ARGS__)
#define SKIP(...)                     XPP_SKIP(__VA_ARGS__)
#define FAIL(...)                     XPP_FAIL(__VA_ARGS__)
#define ADD_FAILURE(...)              XPP_ADD_FAILURE(__VA_ARGS__)
#define SUCCEED(...)                  XPP_SUCCEED(__VA_ARGS__)
#define SCOPED_TRACE(...)             XPP_SCOPED_TRACE(__VA_ARGS__)
#define ASSERT_NO_FATAL_FAILURE(...)  XPP_ASSERT_NO_FATAL_FAILURE(__VA_ARGS__)
#define EXPECT_EXIT(...)              XPP_EXPECT_EXIT(__VA_ARGS__)
#define EXPECT_DEATH(...)             XPP_EXPECT_DEATH(__VA_ARGS__)
#define EXPECT_TRUE(...)              XPP_EXPECT_TRUE(__VA_ARGS__)
#define EXPECT_FALSE(...)             XPP_EXPECT_FALSE(__VA_ARGS__)
#define EXPECT_EQ(...)                XPP_EXPECT_EQ(__VA_ARGS__)
#define EXPECT_NE(...)                XPP_EXPECT_NE(__VA_ARGS__)
#define EXPECT_LT(...)                XPP_EXPECT_LT(__VA_ARGS__)
#define EXPECT_LE(...)                XPP_EXPECT_LE(__VA_ARGS__)
#define EXPECT_GT(...)                XPP_EXPECT_GT(__VA_ARGS__)
#define EXPECT_GE(...)                XPP_EXPECT_GE(__VA_ARGS__)
#define EXPECT_STREQ(...)             XPP_EXPECT_STREQ(__VA_ARGS__)
#define EXPECT_STRNE(...)             XPP_EXPECT_STRNE(__VA_ARGS__)
#define EXPECT_FLOAT_EQ(...)          XPP_EXPECT_FLOAT_EQ(__VA_ARGS__)
#define EXPECT_DOUBLE_EQ(...)         XPP_EXPECT_DOUBLE_EQ(__VA_ARGS__)
#define ASSERT_TRUE(...)              XPP_ASSERT_TRUE(__VA_ARGS__)
#define ASSERT_FALSE(...)             XPP_ASSERT_FALSE(__VA_ARGS__)
#define ASSERT_EQ(...)                XPP_ASSERT_EQ(__VA_ARGS__)
#define ASSERT_NE(...)                XPP_ASSERT_NE(__VA_ARGS__)
#define ASSERT_LT(...)                XPP_ASSERT_LT(__VA_ARGS__)
#define ASSERT_LE(...)                XPP_ASSERT_LE(__VA_ARGS__)
#define ASSERT_GT(...)                XPP_ASSERT_GT(__VA_ARGS__)
#define ASSERT_GE(...)                XPP_ASSERT_GE(__VA_ARGS__)
#define ASSERT_STREQ(...)             XPP_ASSERT_STREQ(__VA_ARGS__)
#define ASSERT_STRNE(...)             XPP_ASSERT_STRNE(__VA_ARGS__)
#define ASSERT_FLOAT_EQ(...)          XPP_ASSERT_FLOAT_EQ(__VA_ARGS__)
#define ASSERT_DOUBLE_EQ(...)         XPP_ASSERT_DOUBLE_EQ(__VA_ARGS__)
#if XPP_HAS_EXCEPTIONS
#define EXPECT_THROW(...)    XPP_EXPECT_THROW(__VA_ARGS__)
#define EXPECT_NO_THROW(...) XPP_EXPECT_NO_THROW(__VA_ARGS__)
#define ASSERT_THROW(...)    XPP_ASSERT_THROW(__VA_ARGS__)
#define ASSERT_NO_THROW(...) XPP_ASSERT_NO_THROW(__VA_ARGS__)
#endif
#endif

#endif // XPP_TEST_SHORT_H
