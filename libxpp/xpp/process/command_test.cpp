/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#ifdef _WIN32
#include <xpp/io/utils.h>
#include <xpp/promise/combinators.h>
#include <xpp/tuple.h>
#endif
#include <xpp/process.h>
#include <xpp/runtime.h>

namespace xpp {
namespace process {
namespace {

static_assert(!std::is_copy_constructible<Child>::value, "exclusive process control");
static_assert(std::is_nothrow_move_constructible<Child>::value, "transferable process control");
static_assert(!std::is_copy_constructible<ChildReader>::value, "one owner per pipe");

TEST(CommandTest, InvalidNativeInputsAndMissingProgramFailAtSpawn) {
  auto runtime = Runtime::builder().build().expect("runtime setup");
  runtime.block_on([] {
    return task::scope([](task::Scope group) {
      const OsChar units[] = {'a', 0, 'b'};
      OsStr        invalid(units, 3);
      for (const auto &command :
           {Command(""), Command(nullptr), Command(invalid), Command("x").arg(invalid),
            Command("x").current_dir(invalid), Command("x").env("A=B", "C"),
            Command("x").env("", "x"), Command("x").env("A", invalid)}) {
        auto result = command.spawn(group);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.unwrap_err().kind(), io::ErrorKind::InvalidInput);
      }
      auto missing = Command("xpp-no-such-child-4df6137").spawn(group);
      ASSERT_FALSE(missing);
      EXPECT_EQ(missing.unwrap_err().kind(), io::ErrorKind::NotFound);
    });
  });
}

TEST(CommandTest, AdmissionClosesBeforeLaunchingAnOsProcess) {
  auto runtime = Runtime::builder().build().expect("runtime setup");
  runtime.block_on([] {
    return task::scope([](task::Scope group) {
      group.cancel();
      EXPECT_THROW(Command("xpp-missing-program").spawn(group), ExecutorClosed);
    });
  });
}

#ifndef _WIN32
TEST(CommandTest, Exit127AndStartupFailureAreDistinct) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope(
      [](task::Scope group) { return Command("/bin/sh").arg("-c").arg("exit 127").status(group); });
  });
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->success());
  EXPECT_FALSE(result->signal());
  EXPECT_EQ(result->code().unwrap(), 127);
  auto failed = runtime.block_on([] {
    return task::scope([](task::Scope group) {
      return Command("/bin/sh").current_dir("/xpp-no-such-dir-3bac2c").output(group);
    });
  });
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.unwrap_err().kind(), io::ErrorKind::NotFound);
}

TEST(CommandTest, OwnsNativeArgumentsAndSeparatesEnvironmentAndWorkingDirectory) {
  Command    command(Path("/bin/sh"));
  const char raw[] = {'x', static_cast<char>(0xff)};
  command.arg("-c")
    .arg("printf '%s|%s|%s|%s' \"$PWD\" \"$XPP_ARG\" \"$1\" \"$2\"; printf '%s' \"$3\" >&2")
    .arg("sh")
    .arg(OsStr(raw, 2))
    .arg("")
    .arg(String::from_utf8("a b; $x '雪'").unwrap())
    .current_dir(PathBuf(Path("/")))
    .env("invalid=key", "ignored")
    .env_clear()
    .env("XPP_ARG", "a")
    .env("XPP_ARG", "b");
  auto runtime = Runtime::builder().build().expect("runtime setup");
  for (int i = 0; i < 2; ++i) {
    auto output = runtime.block_on(
      [&] { return task::scope([&](task::Scope group) { return command.output(group); }); });
    ASSERT_TRUE(output);
    EXPECT_TRUE(output->status.success());
    EXPECT_EQ(output->out, Bytes::from("/|b|x\xff|"));
    EXPECT_EQ(output->err, Bytes::from("a b; $x '雪'"));
  }
}

TEST(CommandTest, EnvironmentOverlayPreservesParentAndMatchesWholeNames) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope([](task::Scope group) {
      return Command("sh")
        .arg("-c")
        .arg("printf '%s:%s:%s' \"$XPP\" \"$XPP_MORE\" \"${PATH:+set}\"")
        .env("XPP_MORE", "long")
        .env("XPP", "short")
        .output(group);
    });
  });
  ASSERT_TRUE(result);
  EXPECT_EQ(result->out, Bytes::from("short:long:set"));
}

TEST(CommandTest, DrainsBothPipesAndPreservesBinaryOutput) {
  auto         runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  const size_t count  = 512 * 1024;
  auto         result = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      return Command("/bin/sh")
        .arg("-c")
        .arg("dd if=/dev/zero bs=16384 count=32 2>/dev/null; "
                             "dd if=/dev/zero bs=16384 count=32 >&2 2>/dev/null; exit 7")
        .output(group, count * 2);
    });
  });
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status.code().unwrap(), 7);
  ASSERT_EQ(result->out.size(), count);
  ASSERT_EQ(result->err.size(), count);
  EXPECT_EQ(result->out[count - 1], 0);
  EXPECT_EQ(result->err[0], 0);
}

TEST(CommandTest, CombinedLimitRejectsTheFirstExcessByteAndStopsAnEndlessWriter) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    capture = [&](const char *script, size_t limit) {
    return runtime.block_on([&] {
      return task::scope([&](task::Scope group) {
        return Command("/bin/sh").arg("-c").arg(script).output(group, limit);
      });
    });
  };
  ASSERT_TRUE(capture("exit 0", 0));
  ASSERT_TRUE(capture("printf abc; printf def >&2", 6));
  auto result = capture("printf abc; printf def >&2", 5);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err().kind(), io::ErrorKind::LimitExceeded);
  auto endless = capture("while :; do printf '0123456789'; done", 4096);
  ASSERT_FALSE(endless);
  EXPECT_EQ(endless.unwrap_err().kind(), io::ErrorKind::LimitExceeded);
}

TEST(CommandTest, InheritedWriterCannotDelayDirectChildExitOrEof) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope_for(2000, [](task::Scope group) {
      return Command("/bin/sh").arg("-c").arg("printf tail; sleep 3 &").output(group);
    });
  });
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  EXPECT_EQ(result.unwrap()->out, Bytes::from("tail"));
}
#else

// Use the test binary itself so the child observes the CRT's actual argv.
Command helper(const wchar_t *mode) {
  wchar_t path[32768];
  DWORD   size = GetModuleFileNameW(nullptr, path, 32768);
  if (!size || size >= 32768) throw std::runtime_error("cannot locate test executable");
  Command command(path);
  command.arg(mode);
  return command;
}

TEST(CommandTest, WindowsNativeArgumentsEnvironmentDirectoryAndExitStatus) {
  wchar_t directory[MAX_PATH];
  DWORD   size = GetWindowsDirectoryW(directory, MAX_PATH);
  ASSERT_GT(size, 0u);
  ASSERT_LT(size, static_cast<DWORD>(MAX_PATH));
  auto command = helper(L"--xpp-args");
  command.arg("")
    .arg(L"abc \"a\" \\")
    .arg(L"\u96ea\U0001d11e")
    .arg("a\\\"b")
    .arg("z\tz")
    .arg(directory)
    .current_dir(directory)
    .env(L"\u00c4_XPP", "old")
    .env(L"\u00e4_xpp", L"\u96ea 2");
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    output = runtime.block_on(
    [&] { return task::scope([&](task::Scope group) { return command.output(group); }); });
  ASSERT_TRUE(output);
  EXPECT_EQ(output->status.code().unwrap(), 127);
  EXPECT_FALSE(output->status.signal());
  EXPECT_EQ(output->out, Bytes::from("hello"));
  EXPECT_EQ(output->err, Bytes::from("error"));
}

TEST(CommandTest, WindowsBinaryPipesPreserveBytesAcrossShortTransfers) {
  auto         runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  Vec<uint8_t> input;
  input.resize(256 * 1024, 0);
  for (size_t i = 0; i < input.len(); ++i)
    input[i] = static_cast<uint8_t>(i);
  Option<ChildStdin> writer;
  auto               result = runtime.block_on([&] {
    return task::scope_for(10000, [&](task::Scope group) {
      auto child = helper(L"--xpp-echo")
                     .stdin_mode(Stdio::Piped)
                     .stdout_mode(Stdio::Piped)
                     .spawn(group)
                     .unwrap();
      writer = child.take_stdin();
      auto send =
        io::write_all(writer.unwrap(), input.data(), input.len()).then([&](io::Result<void> sent) {
          writer.unwrap().close();
          return sent;
        });
      return all(std::move(send), child.wait_with_output(input.len()));
    });
  });
  ASSERT_TRUE(result);
  ASSERT_TRUE(xpp::get<0>(result.unwrap()));
  auto &output = xpp::get<1>(result.unwrap());
  ASSERT_TRUE(output);
  EXPECT_TRUE(output->status.success());
  ASSERT_EQ(output->out.size(), input.len());
  EXPECT_EQ(std::memcmp(output->out.data(), input.data(), input.len()), 0);
}

TEST(CommandTest, WindowsServiceStopsBeforeScopeReturns) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    child = runtime.block_on([] {
    return task::scope_for(
      5000, [](task::Scope group) { return helper(L"--xpp-wait").spawn_service(group).unwrap(); });
  });
  ASSERT_TRUE(child);
  auto status = child.unwrap().wait().await();
  ASSERT_TRUE(status);
  EXPECT_FALSE(status->success());
}
#endif

} // namespace
} // namespace process
} // namespace xpp

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
  if (argc > 1 && std::wcscmp(argv[1], L"--xpp-args") == 0) {
    if (argc != 8 || *argv[2] || std::wcscmp(argv[3], L"abc \"a\" \\") ||
        std::wcscmp(argv[4], L"\u96ea\U0001d11e") || std::wcscmp(argv[5], L"a\\\"b") ||
        std::wcscmp(argv[6], L"z\tz"))
      return 91;
    wchar_t value[16];
    if (GetEnvironmentVariableW(L"\u00c4_XPP", value, 16) != 3 || std::wcscmp(value, L"\u96ea 2"))
      return 92;
    wchar_t cwd[MAX_PATH];
    DWORD   size = GetCurrentDirectoryW(MAX_PATH, cwd);
    if (!size || size >= MAX_PATH || _wcsicmp(cwd, argv[7])) return 93;
    std::fputs("hello", stdout);
    std::fputs("error", stderr);
    return 127;
  }
  if (argc == 2 && std::wcscmp(argv[1], L"--xpp-echo") == 0) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    unsigned char block[16384];
    while (size_t n = std::fread(block, 1, sizeof(block), stdin)) {
      if (std::fwrite(block, 1, n, stdout) != n) return 94;
    }
    return std::ferror(stdin) ? 95 : 0;
  }
  if (argc == 2 && std::wcscmp(argv[1], L"--xpp-wait") == 0) {
    Sleep(60000);
    return 0;
  }
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
#endif
