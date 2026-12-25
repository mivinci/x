// expect: pass
#include <utility>

#include <xpp/path.h>
#include <xpp/runtime.h>

void submit(xpp::Runtime &runtime) {
  xpp::PathBuf path;
  runtime.spawn([path] {
    xpp::PathBuf path_default;
    xpp::PathBuf path_copy(path);
    xpp::PathBuf path_moved(std::move(path_copy));
    (void)path_default.empty();
    (void)path_moved.empty();
    (void)path.len();
    (void)path.empty();
  });
}
