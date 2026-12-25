#include "support.h"

namespace xpp {
struct CString {
  char *borrowed;
};
struct OsString {
  char *borrowed;
};
struct PathBuf {
  char *borrowed;
};
} // namespace xpp

void take_c(xpp::CString) {}
void take_os(xpp::OsString) {}
void take_path(xpp::PathBuf) {}

void submit(demo::Runtime &runtime) {
  // expect-error: task argument has unverified type xpp::CString
  runtime.spawn_migratable(take_c, xpp::CString{nullptr});
  // expect-error: task argument has unverified type xpp::OsString
  runtime.spawn_migratable(take_os, xpp::OsString{nullptr});
  // expect-error: task argument has unverified type xpp::PathBuf
  runtime.spawn_migratable(take_path, xpp::PathBuf{nullptr});
}
