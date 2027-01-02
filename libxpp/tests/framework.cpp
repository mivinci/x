/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/test.h>

namespace {

TEST(Core, Once) {
  int n = 0;
  EXPECT(++n);
  EXPECT_EQ(++n, 2) << ++n;
  REQUIRE(++n == 3);
  EXPECT_EQ(n, 3);
}

TEST(Core, Child) {
  auto dir = xpp::test::temp_dir();
  REQUIRE(dir);
  auto path = dir->to_c_string();
  REQUIRE(path);
  std::printf("child-scratch=%s\n", path.unwrap().c_str());
  std::fflush(stdout);
  EXPECT_EXIT(std::_Exit(27), xpp::test::exited_with_code(27), "");
  EXPECT_DEATH(
    {
      std::fputs("child marker 17\n", stderr);
      std::_Exit(4);
    },
    "child marker [0-9]+");
}

TEST(Core, Directory) {
  const auto dir = xpp::test::temp_dir();
  REQUIRE(dir) << dir.unwrap_err();
  const auto again = xpp::test::temp_dir();
  REQUIRE(again);
  EXPECT_EQ(dir->as_native().data(), again->as_native().data());
  auto name = dir->to_c_string();
  REQUIRE(name);
  std::printf("directory=%s\n", name.unwrap().c_str());
}

TEST(Core, Skip) {
  SKIP() << "optional dependency";
  FAIL() << "unreachable";
}

class Values : public xpp::test::ParamFixture<unsigned> {};
INSTANTIATE_TEST_SUITE_P(Sample, Values, xpp::test::values(2u, 3u));

TEST_P(Values, Range) {
  REQUIRE(param() == 2 || param() == 3);
}

class FailedSetup : public xpp::test::Fixture {
  void set_up() override {
    SCOPED_TRACE("in setup");
    REQUIRE(false) << "first failure";
  }
  void tear_down() override {
    std::puts("fixture cleaned");
  }
};

TEST_F(FailedSetup, Body) {
  std::puts("unreachable");
}

TEST(Bad, Nonfatal) {
  int n = 0;
  EXPECT_EQ(++n, 4) << "count mismatch";
  std::printf("evaluations=%d\n", n);
}

TEST(Bad, Fatal) {
  struct Guard {
    ~Guard() {
      std::puts("scope left");
    }
  } guard;
  REQUIRE(false);
  std::puts("unreachable");
}

TEST(Bad, Returned) {
  EXPECT_EXIT((void)0, xpp::test::exited_with_code(0), "");
}

TEST(Bad, WrongOutput) {
  EXPECT_DEATH(std::_Exit(3), "expected stderr");
}

TEST(Diagnostics, BytePointers) {
  signed char        bytes[] = "not a string operand";
  signed char       *data    = bytes;
  const signed char *view    = data;
  EXPECT_EQ(data, nullptr);
  EXPECT_EQ(view, nullptr);
}

struct Inconsistent : xpp::test::Fixture {
protected:
  static void set_up_suite() {
    std::puts("unreachable");
  }
};

TEST(Inconsistent, Plain) {
  std::puts("unreachable");
}

TEST_F(Inconsistent, WithFixture) {
  std::puts("unreachable");
}

struct SuiteFailure : xpp::test::Fixture {
protected:
  static void set_up_suite() {
    REQUIRE(false) << "suite stopped";
  }
  static void tear_down_suite() {
    std::puts("suite cleaned");
  }
};

TEST_F(SuiteFailure, First) {
  std::puts("unreachable");
}

TEST_F(SuiteFailure, Second) {
  std::puts("unreachable");
}

namespace first {
TEST(Duplicate, Label) {
  std::puts("unreachable");
}
} // namespace first
namespace second {
TEST(Duplicate, Label) {
  std::puts("unreachable");
}
} // namespace second

} // namespace
