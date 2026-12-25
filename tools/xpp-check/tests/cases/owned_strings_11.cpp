// expect: pass
#include <utility>

#include <xpp/c_string.h>
#include <xpp/os_string.h>
#include <xpp/runtime.h>
#include <xpp/string.h>

void submit(xpp::Runtime &runtime) {
  xpp::String   text;
  xpp::CString  c_text;
  xpp::OsString native;
  runtime.spawn([text, c_text, native] {
    xpp::String   text_default;
    xpp::String   text_copy(text);
    xpp::String   text_moved(std::move(text_copy));
    xpp::CString  c_default;
    xpp::CString  c_copy(c_text);
    xpp::CString  c_moved(std::move(c_copy));
    xpp::OsString native_default;
    xpp::OsString native_copy(native);
    xpp::OsString native_moved(std::move(native_copy));
    (void)text_default.empty();
    (void)text_moved.empty();
    (void)text.len();
    (void)text.empty();
    (void)text.char_len();
    (void)text.capacity();
    (void)c_default.empty();
    (void)c_moved.empty();
    (void)c_text.len();
    (void)c_text.empty();
    (void)native_default.empty();
    (void)native_moved.empty();
    (void)native.len();
    (void)native.empty();
  });
}
