/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/path.h>

namespace {

using xpp::OsChar;
using xpp::OsStr;
using xpp::Path;
using xpp::PathBuf;

static_assert(std::is_trivially_copyable<Path>::value, "Path must stay a borrowed view");
static_assert(std::is_convertible<PathBuf &, Path>::value, "lvalue PathBuf must convert to Path");
static_assert(!std::is_convertible<PathBuf &&, Path>::value,
              "rvalue PathBuf must not convert to Path");
static_assert(!std::is_constructible<Path, PathBuf &&>::value,
              "Path must not borrow a temporary PathBuf");
static_assert(!std::is_constructible<Path, const xpp::CString &>::value,
              "Path must not accept narrow CString input");
static_assert(!std::is_constructible<PathBuf, const xpp::CString &>::value,
              "PathBuf must not accept narrow CString input");

#ifndef _WIN32

TEST(PathTest, EmptyRootAndRelativePrefixesAreBorrowedDirectly) {
  Path empty;
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(empty.len(), 0u);
  EXPECT_FALSE(empty.is_absolute());
  EXPECT_FALSE(empty.has_root());
  EXPECT_FALSE(empty.parent());
  EXPECT_FALSE(empty.file_name());
  EXPECT_FALSE(empty.file_stem());
  EXPECT_FALSE(empty.extension());
  EXPECT_EQ(empty.as_os_str(), OsStr());

  Path root("/");
  EXPECT_EQ(root.len(), 1u);
  EXPECT_FALSE(root.empty());
  EXPECT_TRUE(root.is_absolute());
  EXPECT_TRUE(root.has_root());
  EXPECT_FALSE(root.parent());
  EXPECT_FALSE(root.file_name());
  EXPECT_EQ(root.to_string_lossy(), "/");
  EXPECT_EQ(root.to_string().unwrap(), "/");
}

TEST(PathTest, ParentAndFileNameFollowTrailingSeparatorsAndDots) {
  EXPECT_EQ(Path("a").parent().unwrap().as_os_str(), OsStr(""));
  EXPECT_EQ(Path("a/").parent().unwrap().as_os_str(), OsStr(""));
  EXPECT_EQ(Path("a").file_name().unwrap(), OsStr("a"));
  EXPECT_EQ(Path("a/").file_name().unwrap(), OsStr("a"));
  EXPECT_EQ(Path("a/.").parent().unwrap().as_os_str(), OsStr(""));
  EXPECT_EQ(Path("a/.").file_name().unwrap(), OsStr("a"));
  EXPECT_EQ(Path("a/..").parent().unwrap().as_os_str(), OsStr("a"));
  EXPECT_FALSE(Path("a/..").file_name());
  EXPECT_EQ(Path("./a").parent().unwrap().as_os_str(), OsStr("."));
  EXPECT_EQ(Path("./a").file_name().unwrap(), OsStr("a"));
  EXPECT_EQ(Path(".").parent().unwrap().as_os_str(), OsStr(""));
  EXPECT_FALSE(Path(".").file_name());
  EXPECT_EQ(Path("./").parent().unwrap().as_os_str(), OsStr(""));
  EXPECT_FALSE(Path("./").file_name());
  EXPECT_EQ(Path("//a").parent().unwrap().as_os_str(), OsStr("/"));
  EXPECT_EQ(Path("///foo///bar").parent().unwrap().as_os_str(), OsStr("///foo"));
  EXPECT_EQ(Path("/a/b/").parent().unwrap().as_os_str(), OsStr("/a"));
  EXPECT_EQ(Path("/a/..").parent().unwrap().as_os_str(), OsStr("/a"));
  EXPECT_FALSE(Path("/a/..").file_name());
  EXPECT_EQ(Path("/..").parent().unwrap().as_os_str(), OsStr("/"));
  EXPECT_FALSE(Path("/.").parent());

  EXPECT_EQ(Path("...").file_name().unwrap(), OsStr("..."));
  EXPECT_EQ(Path("..foo").file_name().unwrap(), OsStr("..foo"));
  EXPECT_EQ(Path("foo/..bar").file_name().unwrap(), OsStr("..bar"));
}

TEST(PathTest, StemAndExtensionShareTheFinalDotRule) {
  EXPECT_EQ(Path("foo").file_stem().unwrap(), OsStr("foo"));
  EXPECT_FALSE(Path("foo").extension());
  EXPECT_EQ(Path(".foo").file_stem().unwrap(), OsStr(".foo"));
  EXPECT_FALSE(Path(".foo").extension());
  EXPECT_FALSE(Path("..").file_stem());
  EXPECT_FALSE(Path("..").extension());
  EXPECT_EQ(Path("...").file_stem().unwrap(), OsStr(".."));
  EXPECT_EQ(Path("...").extension().unwrap(), OsStr(""));
  EXPECT_EQ(Path("..foo").file_stem().unwrap(), OsStr("."));
  EXPECT_EQ(Path("..foo").extension().unwrap(), OsStr("foo"));
  EXPECT_EQ(Path(".foo.tar.gz").file_stem().unwrap(), OsStr(".foo.tar"));
  EXPECT_EQ(Path(".foo.tar.gz").extension().unwrap(), OsStr("gz"));
  EXPECT_EQ(Path("foo/a.").file_stem().unwrap(), OsStr("a"));
  EXPECT_EQ(Path("foo/a.").extension().unwrap(), OsStr(""));
  EXPECT_EQ(Path("foo/a..").file_stem().unwrap(), OsStr("a."));
  EXPECT_EQ(Path("foo/a..").extension().unwrap(), OsStr(""));
  EXPECT_EQ(Path("foo/.bar.").file_stem().unwrap(), OsStr(".bar"));
  EXPECT_EQ(Path("foo/.bar.").extension().unwrap(), OsStr(""));
}

TEST(PathTest, JoinPreservesLexicalUnitsWithoutNormalization) {
  EXPECT_EQ(Path("").join("x").to_string_lossy(), "x");
  EXPECT_EQ(Path("").join("/x").to_string_lossy(), "/x");
  EXPECT_EQ(Path("a").join("").to_string_lossy(), "a/");
  EXPECT_EQ(Path("a/").join("").to_string_lossy(), "a/");
  EXPECT_EQ(Path("a//").join("").to_string_lossy(), "a//");
  EXPECT_EQ(Path("a/").join("b").to_string_lossy(), "a/b");
  EXPECT_EQ(Path("a/").join("/b").to_string_lossy(), "/b");
  EXPECT_EQ(Path("a").join(".").to_string_lossy(), "a/.");
  EXPECT_EQ(Path("a").join("..").to_string_lossy(), "a/..");
  EXPECT_EQ(Path("a").join("./b").to_string_lossy(), "a/./b");
  EXPECT_EQ(Path(".").join("a").to_string_lossy(), "./a");
  EXPECT_EQ(Path("./").join("a").to_string_lossy(), "./a");
  EXPECT_EQ(Path("./").join("").to_string_lossy(), "./");
  EXPECT_EQ(Path("/").join("").to_string_lossy(), "/");
  EXPECT_EQ(Path("/").join("/x").to_string_lossy(), "/x");
  EXPECT_EQ(Path("/").join("x").to_string_lossy(), "/x");
}

TEST(PathTest, PathBufOwnsAndBorrowsOnlyAsAnLvalue) {
  PathBuf buffer("/tmp");
  EXPECT_EQ(buffer.len(), 4u);
  EXPECT_FALSE(buffer.empty());
  EXPECT_EQ(buffer.as_os_str(), OsStr("/tmp"));

  const PathBuf &view = buffer;
  EXPECT_EQ(view.as_path().as_os_str(), OsStr("/tmp"));
  EXPECT_EQ(buffer.file_name().unwrap(), OsStr("tmp"));
  EXPECT_EQ(buffer.parent().unwrap().as_os_str(), OsStr("/"));
  EXPECT_EQ(buffer.to_string_lossy(), "/tmp");
  EXPECT_EQ(buffer.to_string().unwrap(), "/tmp");
  auto narrow = buffer.to_c_string().unwrap();
  EXPECT_EQ(narrow.as_c_str(), xpp::CStr("/tmp"));
  EXPECT_EQ(buffer.join("x").to_string_lossy(), "/tmp/x");
  EXPECT_EQ(Path("/tmp").join(buffer).to_string_lossy(), "/tmp");

  auto owned = buffer.to_path_buf();
  buffer.push("x");
  EXPECT_EQ(buffer.to_string_lossy(), "/tmp/x");
  EXPECT_EQ(owned.to_string_lossy(), "/tmp");
  auto underlying = std::move(owned).into_os_string();
  EXPECT_EQ(underlying.as_os_str(), OsStr("/tmp"));

  auto built = PathBuf::from_string(xpp::String::from_utf8("/a").unwrap());
  EXPECT_EQ(built.to_string_lossy(), "/a");
  EXPECT_EQ(PathBuf(Path("/a")).to_string_lossy(), "/a");
  EXPECT_EQ(PathBuf(xpp::OsString(OsStr("/a"))).to_string_lossy(), "/a");
}

TEST(PathTest, SelfJoinAndPushAliasTheirOwnStorage) {
  PathBuf buffer("base");
  buffer.push(buffer.as_path());
  EXPECT_EQ(buffer.to_string_lossy(), "base/base");

  PathBuf other("root");
  other.push(other);
  EXPECT_EQ(other.to_string_lossy(), "root/root");

  const PathBuf &alias  = buffer;
  auto           joined = buffer.join(alias);
  EXPECT_EQ(joined.to_string_lossy(), "base/base/base/base");
  EXPECT_EQ(buffer.to_string_lossy(), "base/base");

  PathBuf absolute("/tmp");
  absolute.push(absolute.as_path());
  EXPECT_EQ(absolute.to_string_lossy(), "/tmp");
  EXPECT_EQ(absolute.join(absolute).to_string_lossy(), "/tmp");
}

TEST(PathTest, RawNativeBuffersAndConversionsDoNotTruncate) {
  char raw[] = {'/', 't', 'm', 'p', '/', '\xff', '.', 'x'};
  Path path(raw, sizeof(raw));
  EXPECT_EQ(path.len(), sizeof(raw));
  EXPECT_EQ(path.file_name().unwrap().len(), 3u);
  EXPECT_EQ(path.to_string_lossy(), "/tmp/\uFFFD.x");
  auto encoded = path.to_c_string().unwrap();
  EXPECT_EQ(encoded.as_bytes().size(), sizeof(raw));
  EXPECT_FALSE(path.to_string());

  const char nul[] = {'a', '\0', 'b'};
  Path       embedded(nul, sizeof(nul));
  EXPECT_TRUE(embedded.to_c_string().is_none());
  EXPECT_EQ(embedded.len(), 3u);
  EXPECT_EQ(embedded.as_os_str().as_native()[1], '\0');
  EXPECT_EQ(embedded.to_string().unwrap().len(), 3u);
}

#else

TEST(PathTest, WindowsDriveAndRootRelativePathsUseNativeUnits) {
  Path drive(L"C:");
  EXPECT_EQ(drive.len(), 2u);
  EXPECT_FALSE(drive.is_absolute());
  EXPECT_FALSE(drive.has_root());
  EXPECT_FALSE(drive.parent());
  EXPECT_FALSE(drive.file_name());
  EXPECT_EQ(Path(L"C:").join(L"x").to_string_lossy(), "C:x");

  Path rooted(L"C:\\");
  EXPECT_TRUE(rooted.is_absolute());
  EXPECT_TRUE(rooted.has_root());
  EXPECT_FALSE(rooted.parent());
  EXPECT_FALSE(rooted.file_name());
  EXPECT_TRUE(Path(L"C:/").is_absolute());

  Path relative_root(L"\\a");
  EXPECT_TRUE(relative_root.has_root());
  EXPECT_FALSE(relative_root.is_absolute());
  ASSERT_TRUE(relative_root.parent().is_some());
  EXPECT_EQ(relative_root.parent().unwrap().as_os_str(), OsStr(L"\\"));
  EXPECT_EQ(relative_root.file_name().unwrap(), OsStr(L"a"));

  Path file(L"c:\\foo.txt");
  ASSERT_TRUE(file.parent().is_some());
  EXPECT_EQ(file.parent().unwrap().as_os_str(), OsStr(L"c:\\"));
  EXPECT_EQ(file.file_name().unwrap(), OsStr(L"foo.txt"));
  EXPECT_EQ(file.file_stem().unwrap(), OsStr(L"foo"));
  EXPECT_EQ(file.extension().unwrap(), OsStr(L"txt"));

  Path slash(L"/");
  EXPECT_TRUE(slash.has_root());
  EXPECT_FALSE(slash.is_absolute());
  EXPECT_FALSE(slash.parent());
  EXPECT_FALSE(slash.file_name());
}

TEST(PathTest, WindowsUncDeviceAndVerbatimPrefixes) {
  Path unc(L"\\\\server\\share\\foo.txt");
  EXPECT_TRUE(unc.is_absolute());
  EXPECT_TRUE(unc.has_root());
  ASSERT_TRUE(unc.parent().is_some());
  EXPECT_EQ(unc.parent().unwrap().as_os_str(), OsStr(L"\\\\server\\share\\"));
  EXPECT_EQ(unc.file_name().unwrap(), OsStr(L"foo.txt"));

  Path unc_root(L"//server/share");
  EXPECT_TRUE(unc_root.is_absolute());
  EXPECT_TRUE(unc_root.has_root());
  EXPECT_FALSE(unc_root.parent());
  EXPECT_FALSE(unc_root.file_name());

  Path server_only(L"\\\\server");
  EXPECT_TRUE(server_only.has_root());
  EXPECT_FALSE(server_only.is_absolute());
  ASSERT_TRUE(server_only.parent().is_some());
  EXPECT_EQ(server_only.parent().unwrap().as_os_str(), OsStr(L"\\"));
  EXPECT_EQ(server_only.file_name().unwrap(), OsStr(L"server"));

  Path verbatim(L"\\\\?\\C:\\foo.txt");
  EXPECT_TRUE(verbatim.is_absolute());
  ASSERT_TRUE(verbatim.parent().is_some());
  EXPECT_EQ(verbatim.parent().unwrap().as_os_str(), OsStr(L"\\\\?\\C:\\"));
  EXPECT_EQ(verbatim.file_name().unwrap(), OsStr(L"foo.txt"));
  EXPECT_TRUE(Path(L"\\\\?\\C:/foo.txt").is_absolute());
  ASSERT_TRUE(Path(L"\\\\?\\C:/foo.txt").parent().is_some());
  EXPECT_EQ(Path(L"\\\\?\\C:/foo.txt").parent().unwrap().as_os_str(), OsStr(L"\\\\?\\C:"));
  EXPECT_EQ(Path(L"\\\\?\\C:/foo.txt").file_name().unwrap(), OsStr(L"/foo.txt"));
  Path verbatim_bare(L"\\\\?\\C:");
  EXPECT_TRUE(verbatim_bare.is_absolute());
  EXPECT_TRUE(verbatim_bare.has_root());
  EXPECT_FALSE(verbatim_bare.parent());
  Path verbatim_unc(L"\\\\?\\UNC\\server\\share\\foo.txt");
  EXPECT_TRUE(verbatim_unc.is_absolute());
  ASSERT_TRUE(verbatim_unc.parent().is_some());
  EXPECT_EQ(verbatim_unc.parent().unwrap().as_os_str(), OsStr(L"\\\\?\\UNC\\server\\share\\"));
  EXPECT_TRUE(Path(L"\\\\?\\UNC\\server").is_absolute());
  EXPECT_TRUE(Path(L"\\\\?\\UNC\\server").has_root());
  EXPECT_FALSE(Path(L"\\\\?\\UNC\\server").file_name());
  EXPECT_TRUE(Path(L"\\\\?\\UNC\\").is_absolute());
  EXPECT_TRUE(Path(L"\\\\?\\UNC\\").has_root());
  EXPECT_FALSE(Path(L"\\\\?\\UNC\\").file_name());

  Path device(L"\\\\.\\foo\\bar");
  EXPECT_TRUE(device.is_absolute());
  ASSERT_TRUE(device.parent().is_some());
  EXPECT_EQ(device.parent().unwrap().as_os_str(), OsStr(L"\\\\.\\foo\\"));
  EXPECT_EQ(device.file_name().unwrap(), OsStr(L"bar"));
}

TEST(PathTest, WindowsParentDotsAndJoinRules) {
  ASSERT_TRUE(Path(L".").parent().is_some());
  EXPECT_EQ(Path(L".").parent().unwrap().as_os_str(), OsStr(L""));
  EXPECT_FALSE(Path(L".").file_name());
  ASSERT_TRUE(Path(L"a/b").parent().is_some());
  EXPECT_EQ(Path(L"a/b").parent().unwrap().as_os_str(), OsStr(L"a"));
  EXPECT_EQ(Path(L"a/b").file_name().unwrap(), OsStr(L"b"));
  EXPECT_EQ(Path(L"a/.").parent().unwrap().as_os_str(), OsStr(L""));
  EXPECT_EQ(Path(L"a/.").file_name().unwrap(), OsStr(L"a"));
  EXPECT_EQ(Path(L"a/..").parent().unwrap().as_os_str(), OsStr(L"a"));
  EXPECT_FALSE(Path(L"a/..").file_name());

  EXPECT_EQ(Path(L"").join(L"foo").to_string_lossy(), "foo");
  EXPECT_EQ(Path(L"foo").join(L"").to_string_lossy(), "foo\\");
  EXPECT_EQ(Path(L"foo/").join(L"").to_string_lossy(), "foo/");
  EXPECT_EQ(Path(L"foo").join(L"bar").to_string_lossy(), "foo\\bar");
  EXPECT_EQ(Path(L"foo/").join(L"bar").to_string_lossy(), "foo/bar");
  EXPECT_EQ(Path(L"foo\\").join(L"bar").to_string_lossy(), "foo\\bar");
  EXPECT_EQ(Path(L"foo").join(L"/").to_string_lossy(), "/");
  EXPECT_EQ(Path(L"C:\\a").join(L"\\b").to_string_lossy(), "C:\\b");
  EXPECT_EQ(Path(L"C:\\a").join(L"a\\b").to_string_lossy(), "C:\\a\\a\\b");
  EXPECT_EQ(Path(L"C:foo").join(L"\\bar").to_string_lossy(), "C:\\bar");
  EXPECT_EQ(Path(L"C:\\a").join(L"D:\\b").to_string_lossy(), "D:\\b");
  EXPECT_EQ(Path(L"C:\\a").join(L"C:d").to_string_lossy(), "C:d");
  EXPECT_EQ(Path(L"a\\b").join(L"C:a.txt").to_string_lossy(), "C:a.txt");
  EXPECT_EQ(Path(L"C:\\a").join(L"\\\\?\\UNC\\server\\share").to_string_lossy(),
            "\\\\?\\UNC\\server\\share");
  EXPECT_EQ(Path(L"\\\\server\\share\\foo").join(L"bar").to_string_lossy(),
            "\\\\server\\share\\foo\\bar");
}

TEST(PathTest, WindowsPathBufBorrowsAndSelfJoins) {
  PathBuf buffer(L"C:\\tmp");
  EXPECT_EQ(buffer.len(), 6u);
  EXPECT_FALSE(buffer.empty());
  EXPECT_EQ(buffer.as_os_str(), OsStr(L"C:\\tmp"));
  const PathBuf &view = buffer;
  EXPECT_EQ(view.as_path().as_os_str(), OsStr(L"C:\\tmp"));
  EXPECT_EQ(buffer.file_name().unwrap(), OsStr(L"tmp"));
  ASSERT_TRUE(buffer.parent().is_some());
  EXPECT_EQ(buffer.parent().unwrap().as_os_str(), OsStr(L"C:\\"));
  EXPECT_EQ(buffer.to_string().unwrap(), "C:\\tmp");
  auto narrow = buffer.to_c_string().unwrap();
  EXPECT_EQ(narrow.as_c_str(), xpp::CStr("C:\\tmp"));
  EXPECT_EQ(buffer.join(L"x").to_string_lossy(), "C:\\tmp\\x");
  EXPECT_EQ(Path(L"C:\\tmp").join(buffer).to_string_lossy(), "C:\\tmp");

  auto owned = buffer.to_path_buf();
  buffer.push(L"x");
  EXPECT_EQ(buffer.to_string_lossy(), "C:\\tmp\\x");
  EXPECT_EQ(owned.to_string_lossy(), "C:\\tmp");
  auto underlying = std::move(owned).into_os_string();
  EXPECT_EQ(underlying.as_os_str(), OsStr(L"C:\\tmp"));

  auto built = PathBuf::from_string(xpp::String::from_utf8("C:\\tmp").unwrap());
  EXPECT_EQ(built.to_string_lossy(), "C:\\tmp");
  EXPECT_EQ(PathBuf(Path(L"C:\\tmp")).to_string_lossy(), "C:\\tmp");
  EXPECT_EQ(PathBuf(xpp::OsString(OsStr(L"C:\\tmp"))).to_string_lossy(), "C:\\tmp");

  PathBuf base(L"base");
  base.push(base.as_path());
  EXPECT_EQ(base.to_string_lossy(), "base\\base");
  PathBuf other(L"root");
  other.push(other);
  EXPECT_EQ(other.to_string_lossy(), "root\\root");
  const PathBuf &alias  = base;
  auto           joined = base.join(alias);
  EXPECT_EQ(joined.to_string_lossy(), "base\\base\\base\\base");
  EXPECT_EQ(base.to_string_lossy(), "base\\base");
  PathBuf absolute(L"\\tmp");
  absolute.push(absolute.as_path());
  EXPECT_EQ(absolute.to_string_lossy(), "\\tmp");
  EXPECT_EQ(absolute.join(absolute).to_string_lossy(), "\\tmp");
}

TEST(PathTest, WindowsNativeSurrogatesAndNulArePreserved) {
  OsChar raw[] = {L'/', L't', L'm', L'p', L'/', static_cast<OsChar>(0xd800), L'.', L'x'};
  Path   path(raw, 8);
  EXPECT_EQ(path.len(), 8u);
  EXPECT_EQ(path.file_name().unwrap().len(), 3u);
  EXPECT_EQ(path.to_string_lossy(), "/tmp/\uFFFD.x");
  EXPECT_FALSE(path.to_string());
  EXPECT_FALSE(path.to_c_string());

  OsChar nul[] = {L'a', L'\0', L'b'};
  Path   embedded(nul, 3);
  EXPECT_TRUE(embedded.contains_nul());
  EXPECT_FALSE(embedded.to_c_string());
  EXPECT_EQ(embedded.len(), 3u);
  EXPECT_EQ(embedded.to_string().unwrap().len(), 3u);
  EXPECT_EQ(embedded.as_os_str().as_native()[1], L'\0');

  Path wide(L"雪");
  auto narrow = wide.to_c_string().unwrap();
  EXPECT_EQ(narrow.to_str().unwrap().to_string(), "雪");
}
#endif

} // namespace
