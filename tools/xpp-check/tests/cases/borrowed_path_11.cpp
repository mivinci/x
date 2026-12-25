#include <xpp/path.h>
#include <xpp/runtime.h>

void submit(xpp::Runtime &runtime) {
  xpp::PathBuf path;
  // expect-error: task argument has unverified type xpp::Path
  runtime.spawn([](xpp::Path) {}, path.as_path());
  // expect-error: cannot verify library call 'xpp::PathBuf::as_path'
  runtime.spawn([path] { (void)path.as_path(); });
  runtime.spawn([] {
    // expect-error: cannot verify construction of library type 'xpp::PathBuf'
    auto path = xpp::PathBuf("borrowed");
    (void)path;
  });
}
