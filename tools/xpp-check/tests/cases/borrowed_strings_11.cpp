#include <xpp/c_string.h>
#include <xpp/os_string.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

void submit(xpp::Runtime &runtime) {
  xpp::String   text;
  xpp::CString  c_text;
  xpp::OsString native;
  // expect-error: task argument has unverified type xpp::Str
  runtime.spawn([](xpp::Str) {}, text.as_str());
  // expect-error: task argument has unverified type xpp::CStr
  runtime.spawn([](xpp::CStr) {}, c_text.as_c_str());
  // expect-error: task argument has unverified type xpp::OsStr
  runtime.spawn([](xpp::OsStr) {}, native.as_os_str());
  // expect-error: cannot verify library call 'xpp::String::as_str'
  runtime.spawn([text] { (void)text.as_str(); });
  // expect-error: cannot verify library call 'xpp::CString::as_c_str'
  runtime.spawn([c_text] { (void)c_text.as_c_str(); });
  // expect-error: cannot verify library call 'xpp::OsString::as_os_str'
  runtime.spawn([native] { (void)native.as_os_str(); });
  runtime.spawn([] {
    // expect-error: cannot verify construction of library type 'xpp::CString'
    auto c_text = xpp::CString("borrowed");
    (void)c_text;
    // expect-error: cannot verify construction of library type 'xpp::OsString'
    auto native = xpp::OsString("borrowed");
    (void)native;
  });
}
