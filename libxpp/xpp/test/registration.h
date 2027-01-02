/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_REGISTRATION_H
#define XPP_TEST_REGISTRATION_H

#include <cstddef>
#include <initializer_list>
#include <string>
#include <utility>

#include <xpp/panic.h>
#include <xpp/test/assertion.h>
#include <xpp/test/case.h>
#include <xpp/vec.h>

namespace xpp {
namespace test {

template <class T> class WithParam {
public:
  using Param = T;

  /// The value is stable from set_up() through tear_down().
  const T &param() const {
    XPP_ASSERT(m_param, "parameter requested outside a parameterized test");
    return *m_param;
  }

  void xpp_test_bind(const T &value) {
    m_param = &value;
  }

private:
  const T *m_param = nullptr;
};

template <class T> class ParamFixture : public Fixture, public WithParam<T> {};

template <class T, class... Rest> Vec<T> values(T first, Rest... rest) {
  Vec<T> all(1 + sizeof...(Rest));
  for (const auto &v : {first, static_cast<T>(rest)...})
    all.push(v);
  return all;
}

template <class... T> struct Types {
  template <class Registration> static void each(Registration &registration) {
    static_assert(sizeof...(T) != 0, "a typed suite needs at least one type");
    int added[] = {(registration.template add<T>(), 0)...};
    (void)added;
  }
};

} // namespace test
namespace _ {
namespace testing {

struct Sync {
  using Output = void;
  static Report require(Report failure) {
    return failure;
  }

  template <class CaseType> static void run(CaseType &instance, Location at) {
    auto &fixture = static_cast<test::Fixture &>(instance);
    guarded(at, [&] {
      fixture.set_up();
      if (!stopped()) instance.xpp_test_body();
    });
    guarded(at, [&] { fixture.tear_down(); });
  }
};

template <class Fixture, class Mode> struct XppTestBody : Fixture {
  using XppTestOutput = typename Mode::Output;
  static auto xpp_test_require(Report failure) -> decltype(Mode::require(failure)) {
    return Mode::require(failure);
  }

  // Preserve the inherited hooks' identities across test modes and TUs.
  static SuiteHooks xpp_test_hooks() {
    return {&Fixture::set_up_suite, &Fixture::tear_down_suite};
  }

  template <class Derived, class... Args>
  static void xpp_test_run(Location at, const Args &...args) {
    Derived instance;
    xpp_test_bind_value(instance, args...);
    Mode::run(instance, at);
  }

private:
  static void                    xpp_test_bind_value(Fixture &) {}
  template <class T> static void xpp_test_bind_value(Fixture &fixture, const T &param) {
    fixture.xpp_test_bind(param);
  }
};

template <class Derived, class... Args>
bool register_case(std::string suite, std::string name, Location at, const Args &...args) {
  registry().push(Case{std::move(suite), std::move(name), at, Derived::xpp_test_hooks(),
                       [=] { Derived::template xpp_test_run<Derived>(at, args...); }});
  return true;
}

// Value generators run after all translation units have registered their
// patterns. Tests and instantiations may appear in either order.
inline Vec<void (*)()> &generators() {
  static Vec<void (*)()> list;
  return list;
}

inline bool defer(void (*generate)()) {
  generators().push(generate);
  return true;
}

template <class Fixture> struct Parameters {
  using Param   = typename Fixture::Param;
  using Factory = void (*)(const char *, size_t, const Param &);

  static Vec<Factory> &factories() {
    static Vec<Factory> list;
    return list;
  }

  static bool pattern(Factory fn) {
    factories().push(fn);
    return true;
  }

  template <class Values> static void generate(const char *prefix, const Values &values) {
    for (auto factory : factories()) {
      size_t index = 0;
      for (const auto &param : values)
        factory(prefix, index++, param);
    }
  }
};

template <template <class> class Pattern> struct Typed {
  const char *suite;
  const char *name;
  Location    at;
  size_t      index;

  template <class T> void add(const char *prefix = nullptr) {
    auto group = prefix ? std::string(prefix) + "/" + suite : std::string(suite);
    group += "/" + std::to_string(prefix ? 0 : index++);
    register_case<Pattern<T>>(std::move(group), name, at);
  }

  template <class List> static bool expand(const char *suite, const char *name, Location at) {
    Typed registration{suite, name, at, 0};
    List::each(registration);
    return true;
  }
};

} // namespace testing
} // namespace _
} // namespace xpp

#define XPP_TEST_HERE           \
  ::xpp::_::testing::Location { \
    __FILE__, __LINE__          \
  }
#define XPP_TEST_CLASS(suite, name) XppTest_##suite##_##name
#define XPP_TEST_ENTRY(suite, name, base, mode)                                                  \
  namespace {                                                                                    \
  struct XPP_TEST_CLASS(suite, name) final : ::xpp::_::testing::XppTestBody<base, mode> {        \
    XppTestOutput xpp_test_body();                                                               \
  };                                                                                             \
  const bool xpp_registered_##suite##_##name =                                                   \
    ::xpp::_::testing::register_case<XPP_TEST_CLASS(suite, name)>(#suite, #name, XPP_TEST_HERE); \
  }                                                                                              \
  XPP_TEST_CLASS(suite, name)::XppTestOutput XPP_TEST_CLASS(suite, name)::xpp_test_body()

#define XPP_TEST_SYNC(suite, name, base) XPP_TEST_ENTRY(suite, name, base, ::xpp::_::testing::Sync)
#define XPP_TEST_ASYNC(suite, name, base, mode) \
  XPP_TEST_ENTRY(suite, name, base, XPP_TEST_MODE_##mode)
#define XPP_TEST_TIMED(suite, name, base, mode, ms) \
  XPP_TEST_ENTRY(suite, name, base, XPP_TEST_MODE_##mode::Timed<ms>)
#define XPP_TEST_SELECT(a, b, c, d, fn, ...) fn
#define XPP_TEST_PLAIN(suite, name)          XPP_TEST_SYNC(suite, name, ::xpp::test::Fixture)
#define XPP_TEST_WITH_MODE(suite, name, mode) \
  XPP_TEST_ASYNC(suite, name, ::xpp::test::Fixture, mode)
#define XPP_TEST_WITH_TIMEOUT(suite, name, mode, ms) \
  XPP_TEST_TIMED(suite, name, ::xpp::test::Fixture, mode, ms)
#define XPP_TEST(...)                                                                             \
  XPP_TEST_SELECT(__VA_ARGS__, XPP_TEST_WITH_TIMEOUT, XPP_TEST_WITH_MODE, XPP_TEST_PLAIN, unused) \
  (__VA_ARGS__)

#define XPP_TEST_F_PLAIN(suite, name)             XPP_TEST_SYNC(suite, name, suite)
#define XPP_TEST_F_MODE(suite, name, mode)        XPP_TEST_ASYNC(suite, name, suite, mode)
#define XPP_TEST_F_TIMEOUT(suite, name, mode, ms) XPP_TEST_TIMED(suite, name, suite, mode, ms)
#define XPP_TEST_F(...)                                                                       \
  XPP_TEST_SELECT(__VA_ARGS__, XPP_TEST_F_TIMEOUT, XPP_TEST_F_MODE, XPP_TEST_F_PLAIN, unused) \
  (__VA_ARGS__)

#define XPP_TEST_P(suite, name)                                                               \
  namespace {                                                                                 \
  struct XPP_TEST_CLASS(suite, name) final                                                    \
      : ::xpp::_::testing::XppTestBody<suite, ::xpp::_::testing::Sync> {                      \
    void xpp_test_body();                                                                     \
  };                                                                                          \
  const bool xpp_registered_##suite##_##name = ::xpp::_::testing::Parameters<suite>::pattern( \
    [](const char *prefix, std::size_t index, const suite::Param &param) {                    \
      ::xpp::_::testing::register_case<XPP_TEST_CLASS(suite, name)>(                          \
        std::string(prefix) + "/" #suite, #name "/" + std::to_string(index), XPP_TEST_HERE,   \
        param);                                                                               \
    });                                                                                       \
  }                                                                                           \
  void XPP_TEST_CLASS(suite, name)::xpp_test_body()

#define XPP_INSTANTIATE_TEST_SUITE_P(prefix, suite, ...)                           \
  static const bool xpp_instantiate_##prefix##_##suite = ::xpp::_::testing::defer( \
    [] { ::xpp::_::testing::Parameters<suite>::generate(#prefix, __VA_ARGS__); })

#define XPP_TYPED_TEST_SUITE(suite, ...) using XppTypes_##suite = __VA_ARGS__
#define XPP_TYPED_TEST(suite, name)                                                  \
  namespace {                                                                        \
  template <class TypeParam>                                                         \
  struct XPP_TEST_CLASS(suite, name) final                                           \
      : ::xpp::_::testing::XppTestBody<suite<TypeParam>, ::xpp::_::testing::Sync> {  \
    void xpp_test_body();                                                            \
  };                                                                                 \
  const bool xpp_registered_##suite##_##name =                                       \
    ::xpp::_::testing::Typed<XPP_TEST_CLASS(suite, name)>::expand<XppTypes_##suite>( \
      #suite, #name, XPP_TEST_HERE);                                                 \
  }                                                                                  \
  template <class TypeParam> void XPP_TEST_CLASS(suite, name)<TypeParam>::xpp_test_body()

#endif // XPP_TEST_REGISTRATION_H
