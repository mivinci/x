/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_PREFIXED_H
#define XPP_TEST_PREFIXED_H

#include <xpp/test/registration.h>

#if defined(XPP_HAS_RUNTIME) && XPP_HAS_RUNTIME
#include <xpp/test/async.h>
#endif

#define XPP_TEST_REPORT(kind, text)                                    \
  ::xpp::_::testing::Report {                                          \
    XPP_TEST_HERE, ::xpp::_::testing::Kind::kind, text, xpp_test_check \
  }

#define XPP_TEST_CHECK(action, condition)          \
  switch (0)                                       \
  case 0:                                          \
  default:                                         \
    if (const auto xpp_test_check = (condition)) { \
    } else                                         \
      action = ::xpp::test::Message()

#define XPP_TEST_EXPECT(text, condition) \
  XPP_TEST_CHECK(XPP_TEST_REPORT(Expectation, text), condition)
#define XPP_TEST_ASSERT(text, condition) \
  XPP_TEST_CHECK(return XPP_TEST_REPORT(Fatal, text), condition)

#define XPP_EXPECT(...) XPP_TEST_EXPECT(#__VA_ARGS__, ::xpp::_::testing::truth((__VA_ARGS__), true))
#define XPP_TEST_REQUIRE_DEFAULT(condition)                                   \
  XPP_TEST_CHECK(return xpp_test_require(XPP_TEST_REPORT(Fatal, #condition)), \
                        ::xpp::_::testing::truth((condition), true))
#define XPP_TEST_REQUIRE_FLOW(condition, action)                                   \
  do {                                                                             \
    if (const auto xpp_test_check = ::xpp::_::testing::truth((condition), true)) { \
    } else {                                                                       \
      XPP_TEST_REPORT(Fatal, #condition) = ::xpp::test::Message();                 \
      action ::xpp::_::testing::stop();                                            \
    }                                                                              \
  } while (false)
#define XPP_TEST_REQUIRE_SELECT(a, b, fn, ...) fn
#define XPP_REQUIRE(...)                                                                        \
  XPP_TEST_REQUIRE_SELECT(__VA_ARGS__, XPP_TEST_REQUIRE_FLOW, XPP_TEST_REQUIRE_DEFAULT, unused) \
  (__VA_ARGS__)

#define XPP_SKIP()                                                          \
  XPP_TEST_CHECK(return xpp_test_require(XPP_TEST_REPORT(Skip, "skipped")), \
                        ::xpp::test::Assertion(false))
#define XPP_FAIL()                  XPP_TEST_ASSERT("failure", ::xpp::test::Assertion(false))
#define XPP_ADD_FAILURE()           XPP_TEST_EXPECT("failure", ::xpp::test::Assertion(false))
#define XPP_SUCCEED()               XPP_TEST_EXPECT("", ::xpp::test::Assertion(true))
#define XPP_TEST_CONCAT_INNER(a, b) a##b
#define XPP_TEST_CONCAT(a, b)       XPP_TEST_CONCAT_INNER(a, b)
#define XPP_SCOPED_TRACE(value)                                        \
  ::xpp::_::testing::Trace XPP_TEST_CONCAT(xpp_test_trace_, __LINE__)( \
    XPP_TEST_HERE, (::xpp::test::Message() << (value)).str())

#define XPP_ASSERT_NO_FATAL_FAILURE(...)            \
  XPP_TEST_ASSERT("fatal failure in " #__VA_ARGS__, \
                  ::xpp::_::testing::no_fatal([&] { __VA_ARGS__; }))

#define XPP_EXPECT_EXIT(statement, status, pattern) \
  XPP_TEST_EXPECT("expected exit from " #statement, \
                  ::xpp::_::testing::check_exit([&] { statement; }, status, pattern))
#define XPP_EXPECT_DEATH(statement, pattern) \
  XPP_EXPECT_EXIT(statement, (::xpp::_::testing::Exit{::xpp::_::testing::Exit::Death, 0}), pattern)

#define XPP_EXPECT_TRUE(...) \
  XPP_TEST_EXPECT("expected true: " #__VA_ARGS__, ::xpp::_::testing::truth((__VA_ARGS__), true))
#define XPP_EXPECT_FALSE(...) \
  XPP_TEST_EXPECT("expected false: " #__VA_ARGS__, ::xpp::_::testing::truth((__VA_ARGS__), false))
#define XPP_EXPECT_EQ(a, b) XPP_TEST_EXPECT(#a " == " #b, ::xpp::_::testing::eq((a), (b)))
#define XPP_EXPECT_NE(a, b) XPP_TEST_EXPECT(#a " != " #b, ::xpp::_::testing::ne((a), (b)))
#define XPP_EXPECT_LT(a, b) XPP_TEST_EXPECT(#a " < " #b, ::xpp::_::testing::lt((a), (b)))
#define XPP_EXPECT_LE(a, b) XPP_TEST_EXPECT(#a " <= " #b, ::xpp::_::testing::le((a), (b)))
#define XPP_EXPECT_GT(a, b) XPP_TEST_EXPECT(#a " > " #b, ::xpp::_::testing::gt((a), (b)))
#define XPP_EXPECT_GE(a, b) XPP_TEST_EXPECT(#a " >= " #b, ::xpp::_::testing::ge((a), (b)))
#define XPP_EXPECT_STREQ(a, b) \
  XPP_TEST_EXPECT(#a " == " #b, ::xpp::_::testing::strings((a), (b), true))
#define XPP_EXPECT_STRNE(a, b) \
  XPP_TEST_EXPECT(#a " != " #b, ::xpp::_::testing::strings((a), (b), false))
#define XPP_EXPECT_FLOAT_EQ(a, b) \
  XPP_TEST_EXPECT(#a " ~= " #b, ::xpp::_::testing::floating<float>((a), (b)))
#define XPP_EXPECT_DOUBLE_EQ(a, b) \
  XPP_TEST_EXPECT(#a " ~= " #b, ::xpp::_::testing::floating<double>((a), (b)))
#if XPP_HAS_EXCEPTIONS
#define XPP_EXPECT_THROW(statement, error)                \
  XPP_TEST_EXPECT("expected " #error " from " #statement, \
                  ::xpp::_::testing::throws<error>([&] { statement; }))
#define XPP_EXPECT_NO_THROW(...)                           \
  XPP_TEST_EXPECT("unexpected exception in " #__VA_ARGS__, \
                  ::xpp::_::testing::no_throw([&] { __VA_ARGS__; }))
#endif

#define XPP_ASSERT_TRUE(...) \
  XPP_TEST_ASSERT("expected true: " #__VA_ARGS__, ::xpp::_::testing::truth((__VA_ARGS__), true))
#define XPP_ASSERT_FALSE(...) \
  XPP_TEST_ASSERT("expected false: " #__VA_ARGS__, ::xpp::_::testing::truth((__VA_ARGS__), false))
#define XPP_ASSERT_EQ(a, b) XPP_TEST_ASSERT(#a " == " #b, ::xpp::_::testing::eq((a), (b)))
#define XPP_ASSERT_NE(a, b) XPP_TEST_ASSERT(#a " != " #b, ::xpp::_::testing::ne((a), (b)))
#define XPP_ASSERT_LT(a, b) XPP_TEST_ASSERT(#a " < " #b, ::xpp::_::testing::lt((a), (b)))
#define XPP_ASSERT_LE(a, b) XPP_TEST_ASSERT(#a " <= " #b, ::xpp::_::testing::le((a), (b)))
#define XPP_ASSERT_GT(a, b) XPP_TEST_ASSERT(#a " > " #b, ::xpp::_::testing::gt((a), (b)))
#define XPP_ASSERT_GE(a, b) XPP_TEST_ASSERT(#a " >= " #b, ::xpp::_::testing::ge((a), (b)))
#define XPP_ASSERT_STREQ(a, b) \
  XPP_TEST_ASSERT(#a " == " #b, ::xpp::_::testing::strings((a), (b), true))
#define XPP_ASSERT_STRNE(a, b) \
  XPP_TEST_ASSERT(#a " != " #b, ::xpp::_::testing::strings((a), (b), false))
#define XPP_ASSERT_FLOAT_EQ(a, b) \
  XPP_TEST_ASSERT(#a " ~= " #b, ::xpp::_::testing::floating<float>((a), (b)))
#define XPP_ASSERT_DOUBLE_EQ(a, b) \
  XPP_TEST_ASSERT(#a " ~= " #b, ::xpp::_::testing::floating<double>((a), (b)))
#if XPP_HAS_EXCEPTIONS
#define XPP_ASSERT_THROW(statement, error)                \
  XPP_TEST_ASSERT("expected " #error " from " #statement, \
                  ::xpp::_::testing::throws<error>([&] { statement; }))
#define XPP_ASSERT_NO_THROW(...)                           \
  XPP_TEST_ASSERT("unexpected exception in " #__VA_ARGS__, \
                  ::xpp::_::testing::no_throw([&] { __VA_ARGS__; }))
#endif

#endif // XPP_TEST_PREFIXED_H
