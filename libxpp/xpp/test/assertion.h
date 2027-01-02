/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_ASSERTION_H
#define XPP_TEST_ASSERTION_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>

#include <xpp/test/case.h>

namespace xpp {
namespace test {

/// A predicate can attach a reason to a failed boolean assertion.
class Assertion {
public:
  explicit Assertion(bool success) : m_success(success) {}
  explicit operator bool() const {
    return m_success;
  }

  template <class T> Assertion &operator<<(const T &value) {
    std::ostringstream out;
    out << value;
    m_reason += out.str();
    return *this;
  }

  const std::string &reason() const {
    return m_reason;
  }

private:
  bool        m_success;
  std::string m_reason;
};

class Message {
public:
  template <class T> Message &operator<<(const T &value) {
    m_text << value;
    return *this;
  }
  Message &operator<<(const Message &value) {
    m_text << value.str();
    return *this;
  }
  std::string str() const {
    return m_text.str();
  }

private:
  std::ostringstream m_text;
};

inline _::testing::Exit exited_with_code(int code) {
  return {_::testing::Exit::Code, code};
}
inline _::testing::Exit killed_by_signal(int signal) {
  return {_::testing::Exit::Signal, signal};
}

} // namespace test
namespace _ {
namespace testing {

using test::Assertion;

template <class T>
auto print_value(std::ostream &out, const T &value, int) -> decltype(out << value, void()) {
  out << value;
}

template <class T>
typename std::enable_if<std::is_enum<T>::value>::type print_value(std::ostream &out, const T &value,
                                                                  long) {
  out << +static_cast<typename std::underlying_type<T>::type>(value);
}

template <class T>
typename std::enable_if<!std::is_enum<T>::value>::type print_value(std::ostream &out, const T &,
                                                                   long) {
  out << "<unprintable>";
}

template <class T> void print(std::ostream &out, const T &value) {
  print_value(out, value, 0);
}

// Binary comparisons on char pointers compare addresses. Only string
// assertions may assume that the buffers are NUL-terminated.
inline void print(std::ostream &out, const char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, const signed char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, signed char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, const unsigned char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, unsigned char *p) {
  out << static_cast<const void *>(p);
}
inline void print(std::ostream &out, signed char v) {
  out << +v;
}
inline void print(std::ostream &out, unsigned char v) {
  out << +v;
}
inline void print(std::ostream &out, std::nullptr_t) {
  out << "nullptr";
}

inline void print(std::ostream &out, char32_t v) {
  out << static_cast<uint32_t>(v);
}
inline void print(std::ostream &out, char16_t v) {
  out << static_cast<uint16_t>(v);
}
inline void print(std::ostream &out, wchar_t v) {
  out << static_cast<uint32_t>(v);
}

template <class T> std::string describe(const T &value) {
  std::ostringstream out;
  out << std::boolalpha;
  out.precision(std::numeric_limits<double>::max_digits10);
  print(out, value);
  return out.str();
}

template <class T> Assertion truth(const T &value, bool expected) {
  return Assertion(static_cast<bool>(value) == expected);
}

inline Assertion truth(const Assertion &value, bool expected) {
  return expected ? value : Assertion(!value);
}

template <class A, class B> Assertion unequal(const A &left, const B &right) {
  return Assertion(false) << "\n  left: " << describe(left) << "\n  right: " << describe(right);
}

#define XPP_TEST_COMPARE(name, op)                                            \
  template <class A, class B> Assertion name(const A &left, const B &right) { \
    if (left op right) return Assertion(true);                                \
    return unequal(left, right);                                              \
  }

XPP_TEST_COMPARE(eq, ==)
XPP_TEST_COMPARE(ne, !=)
XPP_TEST_COMPARE(lt, <)
XPP_TEST_COMPARE(le, <=)
XPP_TEST_COMPARE(gt, >)
XPP_TEST_COMPARE(ge, >=)
#undef XPP_TEST_COMPARE

inline Assertion strings(const char *left, const char *right, bool expected) {
  const bool same = left == right || (left && right && std::strcmp(left, right) == 0);
  if (same == expected) return Assertion(true);
  return Assertion(false) << "\n  left: " << (left ? left : "nullptr")
                          << "\n  right: " << (right ? right : "nullptr");
}

template <class T> Assertion floating(T left, T right) {
  if (!std::isnan(left) && !std::isnan(right)) {
    T next = left;
    for (int i = 0; i < 4 && next != right; ++i)
      next = std::nextafter(next, right);
    if (next == right) return Assertion(true);
  }
  return unequal(left, right);
}

template <class F> Assertion no_fatal(F &&fn) {
  const auto before = fatal_count();
  fn();
  return Assertion(fatal_count() == before);
}

#if XPP_HAS_EXCEPTIONS
template <class Error, class F> Assertion throws(F &&fn) {
  try {
    fn();
  } catch (const Error &) {
    return Assertion(true);
  } catch (...) {
    return Assertion(false) << "unexpected exception type";
  }
  return Assertion(false) << "no exception thrown";
}

template <class F> Assertion no_throw(F &&fn) {
  try {
    fn();
    return Assertion(true);
  } catch (const std::exception &e) {
    return Assertion(false) << e.what();
  } catch (...) {
    return Assertion(false) << "unknown exception";
  }
}
#endif

template <class F> Assertion check_exit(F &&fn, Exit mode, const char *pattern) {
  auto reason = state().check_exit(std::forward<F>(fn), mode, pattern);
  if (reason.empty()) return Assertion(true);
  return Assertion(false) << reason;
}

// The assignment has lower precedence than <<. Extra diagnostic arguments
// are evaluated only when the condition fails, before returning to the caller.
struct Report {
  Location         at;
  Kind             kind;
  const char      *expression;
  const Assertion &check;

  void operator=(const test::Message &extra) const {
    std::string message(expression);
    if (!check.reason().empty()) message += " " + check.reason();
    const auto text = extra.str();
    if (!text.empty()) message += " " + text;
    report(at, kind, std::move(message));
  }
};

// ADL selects this fallback in ordinary void helpers. An async test binds
// the same expression to a member that returns a failed Promise<void>.
inline Report xpp_test_require(Report failure) {
  return failure;
}

} // namespace testing
} // namespace _
} // namespace xpp

#endif // XPP_TEST_ASSERTION_H
