/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * tls_test.cpp — Tests for xpp::net::TlsConfig and TlsContext.
 */

#include <atomic>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/net/tls.h>
#include <xpp/string.h>
#include <xpp/vec.h>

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

TEST(TlsConfigTest, AlpnAcceptsCompatAndNativeListsAndMovesPointers) {
  TlsConfig        conf;
  Vec<std::string> legacy;
  legacy.push(std::string("h2"));
  legacy.push(std::string("http/1.1"));
  conf.with_alpn(legacy);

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
  assigned.with_alpn(legacy);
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
