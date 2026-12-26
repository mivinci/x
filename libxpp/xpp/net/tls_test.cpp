/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_test.cpp — Tests for xpp::net::TlsConfig and TlsContext.
 */

#include <atomic>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/c_string.h>
#include <xpp/net/tls.h>
#include <xpp/path.h>
#include <xpp/string.h>
#include <xpp/vec.h>

using xpp::CString;
using xpp::Path;
using xpp::PathBuf;
using xpp::String;
using xpp::Vec;
using xpp::net::TlsConfig;
using xpp::net::TlsContext;

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
constexpr bool has_tls = true;
#else
constexpr bool has_tls = false;
#endif

// Run first so the workers exercise TLS initialization in a fresh process.
TEST(TlsContextTest, ConcurrentFirstUse) {
  constexpr unsigned    count = 4;
  std::atomic<unsigned> ready{0};
  std::thread           workers[count];
  for (auto &worker : workers) {
    worker = std::thread([&ready] {
      ++ready;
      while (ready.load() != count)
        std::this_thread::yield();
      TlsContext context(TlsConfig::client());
      EXPECT_EQ(context.is_valid(), has_tls);
    });
  }
  for (auto &worker : workers)
    worker.join();
}

TEST(TlsContextTest, ClientContextReflectsBackendAvailability) {
  TlsContext ctx(TlsConfig::client());
  EXPECT_EQ(ctx.is_valid(), has_tls);
  EXPECT_EQ(static_cast<bool>(ctx), has_tls);
}

TEST(TlsContextTest, ServerContextMissingCertFails) {
  // Server config requires valid cert/key files. Non-existent paths should fail.
  TlsContext ctx(TlsConfig::server("nonexistent.pem", "nonexistent.key"));
  EXPECT_FALSE(ctx.is_valid());
}

TEST(TlsContextTest, MoveSemantics) {
  TlsContext ctx(TlsConfig::client());
  ASSERT_EQ(ctx.is_valid(), has_tls);

  TlsContext moved = std::move(ctx);
  EXPECT_EQ(moved.is_valid(), has_tls);
  EXPECT_FALSE(ctx.is_valid()); // moved-from is invalid
}

TEST(TlsContextTest, MoveAssignmentTransfersHandleAndResetsSource) {
  TlsContext source(TlsConfig::client());
  ASSERT_EQ(source.is_valid(), has_tls);
  xTlsCtx handle = source.raw();

  TlsContext target(TlsConfig::client_insecure());
  ASSERT_EQ(target.is_valid(), has_tls);
  target = std::move(source);

  EXPECT_EQ(target.raw(), handle);
  EXPECT_EQ(target.is_valid(), has_tls);
  EXPECT_FALSE(source.is_valid());
  EXPECT_EQ(source.raw(), nullptr);
}

TEST(TlsConfigTest, BuilderSetters) {
  auto conf =
    TlsConfig::client().with_cert("/tmp/cert.pem").with_key("/tmp/key.pem").with_skip_verify(true);
  EXPECT_STREQ(conf.cert(), "/tmp/cert.pem");
  EXPECT_STREQ(conf.key(), "/tmp/key.pem");
  EXPECT_TRUE(conf.skip_verify());
}

TEST(TlsConfigTest, ClientInsecure) {
  TlsConfig conf = TlsConfig::client_insecure();
  EXPECT_TRUE(conf.skip_verify());
}

TEST(TlsConfigTest, NullAndEmptyStringsKeepPointerIdentityAcrossMoves) {
  TlsConfig source =
    TlsConfig::client().with_cert(nullptr).with_key("").with_ca(nullptr).with_key_password("");
  EXPECT_EQ(source.raw()->cert, nullptr);
  ASSERT_NE(source.raw()->key, nullptr);
  EXPECT_STREQ(source.raw()->key, "");
  EXPECT_EQ(source.raw()->ca, nullptr);
  ASSERT_NE(source.raw()->key_password, nullptr);
  EXPECT_STREQ(source.raw()->key_password, "");

  const char *key_storage      = source.raw()->key;
  const char *password_storage = source.raw()->key_password;

  TlsConfig moved(std::move(source));
  EXPECT_EQ(source.raw()->cert, nullptr);
  EXPECT_EQ(source.raw()->key, nullptr);
  EXPECT_EQ(source.raw()->ca, nullptr);
  EXPECT_EQ(source.raw()->key_password, nullptr);
  EXPECT_EQ(moved.raw()->cert, nullptr);
  EXPECT_EQ(moved.raw()->key, key_storage);
  EXPECT_EQ(moved.raw()->ca, nullptr);
  EXPECT_EQ(moved.raw()->key_password, password_storage);
  EXPECT_STREQ(moved.raw()->key, "");
  EXPECT_STREQ(moved.raw()->key_password, "");

  TlsConfig assigned = TlsConfig::server("old-cert.pem", "old-key.pem", "old-ca.pem");
  assigned           = std::move(moved);
  EXPECT_EQ(moved.raw()->key, nullptr);
  EXPECT_EQ(moved.raw()->key_password, nullptr);
  EXPECT_EQ(assigned.raw()->cert, nullptr);
  EXPECT_EQ(assigned.raw()->key, key_storage);
  EXPECT_EQ(assigned.raw()->ca, nullptr);
  EXPECT_EQ(assigned.raw()->key_password, password_storage);
  EXPECT_STREQ(assigned.raw()->key, "");
  EXPECT_STREQ(assigned.raw()->key_password, "");

  TlsConfig server = TlsConfig::server(nullptr, "");
  EXPECT_EQ(server.raw()->cert, nullptr);
  ASSERT_NE(server.raw()->key, nullptr);
  EXPECT_STREQ(server.raw()->key, "");
}

TEST(TlsConfigTest, EmbeddedNulRejectsWholeAlpnUpdate) {
  TlsConfig   conf;
  Vec<String> protocols;
  protocols.push(String::from_utf8("h2").unwrap());
  conf.with_alpn(protocols);
  const auto previous = conf.raw()->alpn;
  protocols.push(String::from_utf8("h3\0hidden", 9).unwrap());
  EXPECT_THROW(conf.with_alpn(protocols), std::invalid_argument);
  EXPECT_EQ(conf.raw()->alpn, previous);
  EXPECT_STREQ(conf.raw()->alpn[0], "h2");
  EXPECT_EQ(conf.raw()->alpn[1], nullptr);
}

TEST(TlsConfigTest, AlpnOwnsCStringAndStringListsAndMovesPointers) {
  Vec<CString> protocols;
  protocols.push(CString("h2"));
  protocols.push(CString("http/1.1"));
  auto conf = TlsConfig::client().with_alpn(protocols);
  protocols.clear();

  ASSERT_NE(conf.raw()->alpn, nullptr);
  EXPECT_STREQ(conf.raw()->alpn[0], "h2");
  EXPECT_STREQ(conf.raw()->alpn[1], "http/1.1");
  EXPECT_EQ(conf.raw()->alpn[2], nullptr);
  EXPECT_EQ(TlsContext(conf).is_valid(), has_tls);

  Vec<String> native;
  native.push(String::from_utf8("h3").unwrap());
  native.push(String::from_utf8("h2").unwrap());
  conf.with_alpn(native);
  EXPECT_EQ(TlsContext(conf).is_valid(), has_tls);

  // Keep an empty string distinct from the terminator when moving storage.
  // An empty protocol name cannot be used for ALPN negotiation.
  native.truncate(1);
  native.push(String::from_utf8("").unwrap());
  conf.with_alpn(native);
  native.clear();

  ASSERT_NE(conf.raw()->alpn, nullptr);
  EXPECT_STREQ(conf.raw()->alpn[0], "h3");
  ASSERT_NE(conf.raw()->alpn[1], nullptr);
  EXPECT_STREQ(conf.raw()->alpn[1], "");
  EXPECT_EQ(conf.raw()->alpn[2], nullptr);
  const char **alpn_storage = conf.raw()->alpn;
  const char  *h3_storage   = conf.raw()->alpn[0];

  TlsConfig moved(std::move(conf));
  EXPECT_EQ(conf.raw()->alpn, nullptr);
  EXPECT_EQ(moved.raw()->alpn, alpn_storage);
  EXPECT_EQ(moved.raw()->alpn[0], h3_storage);
  EXPECT_STREQ(moved.raw()->alpn[0], "h3");
  ASSERT_NE(moved.raw()->alpn[1], nullptr);
  EXPECT_STREQ(moved.raw()->alpn[1], "");
  EXPECT_EQ(moved.raw()->alpn[2], nullptr);

  TlsConfig assigned;
  protocols.push(CString("\xff"));
  assigned.with_alpn(std::move(protocols));
  EXPECT_STREQ(assigned.raw()->alpn[0], "\xff");
  assigned = std::move(moved);
  EXPECT_EQ(moved.raw()->alpn, nullptr);
  EXPECT_EQ(assigned.raw()->alpn, alpn_storage);
  EXPECT_EQ(assigned.raw()->alpn[0], h3_storage);
  EXPECT_STREQ(assigned.raw()->alpn[0], "h3");
  ASSERT_NE(assigned.raw()->alpn[1], nullptr);
  EXPECT_STREQ(assigned.raw()->alpn[1], "");
  EXPECT_EQ(assigned.raw()->alpn[2], nullptr);

  Vec<String> empty;
  assigned.with_alpn(empty);
  EXPECT_EQ(assigned.raw()->alpn, nullptr);
}

TEST(TlsConfigTest, NativePathOverloadsUseTypedValuesAndPreserveQualifiers) {
  static_assert(std::is_same<decltype(std::declval<TlsConfig &>().with_cert(std::declval<Path>())),
                             TlsConfig &>::value,
                "lvalue certificate setter returns TlsConfig&");
  static_assert(
    std::is_same<decltype(std::move(std::declval<TlsConfig>()).with_cert(std::declval<Path>())),
                 TlsConfig &&>::value,
    "rvalue certificate setter returns TlsConfig&&");
  static_assert(std::is_same<decltype(std::declval<TlsConfig &>().with_key(std::declval<Path>())),
                             TlsConfig &>::value,
                "lvalue key setter returns TlsConfig&");
  static_assert(
    std::is_same<decltype(std::move(std::declval<TlsConfig>()).with_key(std::declval<Path>())),
                 TlsConfig &&>::value,
    "rvalue key setter returns TlsConfig&&");
  static_assert(std::is_same<decltype(std::declval<TlsConfig &>().with_ca(std::declval<Path>())),
                             TlsConfig &>::value,
                "lvalue CA setter returns TlsConfig&");
  static_assert(
    std::is_same<decltype(std::move(std::declval<TlsConfig>()).with_ca(std::declval<Path>())),
                 TlsConfig &&>::value,
    "rvalue CA setter returns TlsConfig&&");

  PathBuf   cert_buf = PathBuf::from_string(String::from_utf8("/tmp/native-cert.pem").unwrap());
  PathBuf   key_buf  = PathBuf::from_string(String::from_utf8("/tmp/native-key.pem").unwrap());
  PathBuf   ca_buf   = PathBuf::from_string(String::from_utf8("/tmp/native-ca.pem").unwrap());
  Path      cert_path(cert_buf);
  Path      key_path(key_buf);
  TlsConfig conf = TlsConfig::server(cert_path, key_path, ca_buf.as_path());
  EXPECT_STREQ(conf.cert(), "/tmp/native-cert.pem");
  EXPECT_STREQ(conf.key(), "/tmp/native-key.pem");
  EXPECT_STREQ(conf.ca(), "/tmp/native-ca.pem");

  auto moved = TlsConfig::client().with_cert(cert_buf).with_key(key_buf).with_ca(ca_buf);
  EXPECT_STREQ(moved.raw()->cert, "/tmp/native-cert.pem");
  EXPECT_STREQ(moved.raw()->key, "/tmp/native-key.pem");
  EXPECT_STREQ(moved.raw()->ca, "/tmp/native-ca.pem");
}

TEST(TlsConfigTest, NativePathsCopyBytesAndSurviveTemporaryStorage) {
  TlsConfig conf;
  {
    PathBuf cert_buf = PathBuf::from_string(String::from_utf8("/tmp/temp-cert.pem").unwrap());
    PathBuf key_buf  = PathBuf::from_string(String::from_utf8("/tmp/temp-key.pem").unwrap());
    PathBuf ca_buf   = PathBuf::from_string(String::from_utf8("/tmp/temp-ca.pem").unwrap());
    conf.with_cert(cert_buf.as_path()).with_key(key_buf.as_path()).with_ca(ca_buf.as_path());
  }
  EXPECT_STREQ(conf.raw()->cert, "/tmp/temp-cert.pem");
  EXPECT_STREQ(conf.raw()->key, "/tmp/temp-key.pem");
  EXPECT_STREQ(conf.raw()->ca, "/tmp/temp-ca.pem");
  const char *cert_storage = conf.raw()->cert;
  TlsConfig   moved(std::move(conf));
  EXPECT_EQ(moved.raw()->cert, cert_storage);
  EXPECT_STREQ(moved.raw()->cert, "/tmp/temp-cert.pem");
}

TEST(TlsConfigTest, EmbeddedNulInNativePathsThrowsWithoutMutation) {
  TlsConfig         conf         = TlsConfig::server("old-cert.pem", "old-key.pem", "old-ca.pem");
  const char       *old_cert     = conf.raw()->cert;
  const char       *old_key      = conf.raw()->key;
  const char       *old_ca       = conf.raw()->ca;
  const xpp::OsChar cert_units[] = {'b', 'a', 'd', 0, 'p', 'e', 'm'};
  const xpp::OsChar key_units[]  = {'b', 'a', 'd', 0, 'k', 'e', 'y'};
  const xpp::OsChar ca_units[]   = {'b', 'a', 'd', 0, 'c', 'a'};

  EXPECT_THROW(conf.with_cert(Path(cert_units, sizeof(cert_units) / sizeof(xpp::OsChar))),
               std::invalid_argument);
  EXPECT_THROW(conf.with_key(Path(key_units, sizeof(key_units) / sizeof(xpp::OsChar))),
               std::invalid_argument);
  EXPECT_THROW(conf.with_ca(Path(ca_units, sizeof(ca_units) / sizeof(xpp::OsChar))),
               std::invalid_argument);
  EXPECT_EQ(conf.raw()->cert, old_cert);
  EXPECT_EQ(conf.raw()->key, old_key);
  EXPECT_EQ(conf.raw()->ca, old_ca);
  EXPECT_STREQ(conf.raw()->cert, "old-cert.pem");
  EXPECT_STREQ(conf.raw()->key, "old-key.pem");
  EXPECT_STREQ(conf.raw()->ca, "old-ca.pem");
}

TEST(TlsConfigTest, NativePathBytesAreCopiedForBackendConsumption) {
  TlsConfig conf;
  {
    xpp::OsChar units[] = {'/', 't', 'm', 'p', '/', 'l', 'i', 'f', 'e', 't', 'i',
                           'm', 'e', '-', 'c', 'e', 'r', 't', '.', 'p', 'e', 'm'};
    Path        path(units, sizeof(units) / sizeof(xpp::OsChar));
    conf.with_cert(path);
    units[0] = 'x';
  }
  EXPECT_STREQ(conf.raw()->cert, "/tmp/lifetime-cert.pem");
  const char *storage = conf.raw()->cert;
  TlsConfig   moved(std::move(conf));
  EXPECT_EQ(moved.raw()->cert, storage);
  EXPECT_STREQ(moved.raw()->cert, "/tmp/lifetime-cert.pem");
}

#ifndef _WIN32
TEST(TlsConfigTest, UnixNativePathsPreserveArbitraryNonUtf8Bytes) {
  const char units[] = {'/', 't', 'm', 'p', '/', static_cast<char>(0xff), '.', 'p', 'e', 'm'};
  Path       path(units, sizeof(units));
  auto       text = path.to_c_string();
  ASSERT_TRUE(text);
  EXPECT_EQ(text.unwrap().len(), sizeof(units));
  EXPECT_EQ(std::memcmp(text.unwrap().c_str(), units, sizeof(units)), 0);

  TlsConfig conf = TlsConfig::client().with_ca(path);
  ASSERT_NE(conf.raw()->ca, nullptr);
  EXPECT_EQ(std::memcmp(conf.raw()->ca, units, sizeof(units)), 0);
  EXPECT_EQ(conf.raw()->ca[sizeof(units)], '\0');
}
#endif

#ifdef _WIN32
TEST(TlsConfigTest, WindowsRejectsUnpairedSurrogatesBeforeReplacingConfig) {
  TlsConfig         conf     = TlsConfig::client().with_cert("old-cert.pem");
  const char       *old_cert = conf.raw()->cert;
  const xpp::OsChar bad[]    = {static_cast<xpp::OsChar>(0xd800), L'a',
                                static_cast<xpp::OsChar>(0xdc00)};
  EXPECT_THROW(conf.with_cert(Path(bad, 3)), std::invalid_argument);
  EXPECT_EQ(conf.raw()->cert, old_cert);
  EXPECT_STREQ(conf.raw()->cert, "old-cert.pem");
}

#if defined(X_HAS_MBEDTLS)
TEST(TlsConfigTest, WindowsMbedTlsRejectsUnroundtrippableAnsiPath) {
  if (GetACP() == CP_UTF8) return;
  TlsConfig         conf  = TlsConfig::client().with_cert("old-cert.pem");
  const xpp::OsChar bad[] = {static_cast<xpp::OsChar>(0xd83e), static_cast<xpp::OsChar>(0xdd80)};
  EXPECT_THROW(conf.with_cert(Path(bad, 2)), std::invalid_argument);
  EXPECT_STREQ(conf.raw()->cert, "old-cert.pem");
}
#endif
#endif
