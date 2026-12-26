/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * url_test.cpp — Tests for xpp::net::Url.
 */

#include "url.h"

#include <utility>

#include <gtest/gtest.h>
#include <xpp/c_string.h>
#include <xpp/span.h>
#include <xpp/string.h>

using xpp::net::Url;
using xpp::net::UrlParseError;

TEST(UrlTest, AcceptsOwnedTextAndRejectsEmbeddedNul) {
  auto parsed = Url::parse(xpp::String::from_utf8("https://example.com/a").unwrap());
  ASSERT_TRUE(parsed.is_ok());
  EXPECT_STREQ(parsed.unwrap().path().c_str(), "/a");
  const char raw[] = "https://example.com/a\0b";
  auto       text  = xpp::String::from_utf8(raw, sizeof(raw) - 1).unwrap();
  EXPECT_EQ(Url::parse(text).unwrap_err(), UrlParseError::InvalidFormat);
  EXPECT_EQ(Url::parse(text.as_str()).unwrap_err(), UrlParseError::InvalidFormat);
  EXPECT_EQ(Url::parse(xpp::Span<const char>(raw, sizeof(raw) - 1)).unwrap_err(),
            UrlParseError::InvalidFormat);
  EXPECT_EQ(Url::parse(xpp::String()).unwrap_err(), UrlParseError::Empty);
}

TEST(UrlTest, CopiesOnlyTheBorrowedUtf8Slice) {
  auto text = xpp::String::from_utf8("https://example.com/雪#ignored").unwrap();
  auto view = text.as_str().substr(0, sizeof("https://example.com/雪") - 1);
  auto url  = Url::parse(view);
  ASSERT_TRUE(url.is_ok());
  text      = xpp::String();
  auto path = url->path();
  auto utf8 = path.to_str();
  ASSERT_TRUE(utf8);
  EXPECT_EQ(utf8.unwrap().to_string(), "/雪");
  EXPECT_TRUE(url->fragment().empty());
  EXPECT_TRUE(url->port().empty());
}

TEST(UrlTest, RawComponentsOwnTheirBytesAndTerminator) {
  xpp::CString path;
  {
    const char raw[] = "http://user:pass@host:8080/\xff?x=y#end";
    auto       url   = Url::parse(xpp::Span<const char>(raw, sizeof(raw) - 1));
    ASSERT_TRUE(url.is_ok());
    EXPECT_STREQ(url->userinfo().c_str(), "user:pass");
    EXPECT_STREQ(url->host().c_str(), "host");
    EXPECT_STREQ(url->port().c_str(), "8080");
    EXPECT_STREQ(url->query().c_str(), "x=y");
    EXPECT_STREQ(url->fragment().c_str(), "end");
    path = url->path();
  }
  EXPECT_EQ(path.len(), 2u);
  EXPECT_STREQ(path.c_str(), "/\xff");
  EXPECT_FALSE(path.to_str());
}

TEST(UrlTest, ParseValidUrl) {
  auto r = Url::parse("https://example.com:8080/path?q=1");
  ASSERT_TRUE(r.is_ok());
  auto u = std::move(r).unwrap();
  EXPECT_STREQ(u.scheme().c_str(), "https");
  EXPECT_STREQ(u.host().c_str(), "example.com");
  EXPECT_EQ(u.port_num(), 8080);
  EXPECT_STREQ(u.path().c_str(), "/path");
  EXPECT_STREQ(u.query().c_str(), "q=1");
}

TEST(UrlTest, ParseInvalidUrl) {
  auto r = Url::parse("not a url");
  EXPECT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err(), UrlParseError::InvalidFormat);
}

TEST(UrlTest, ParseEmpty) {
  auto r = Url::parse("");
  EXPECT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err(), UrlParseError::Empty);
}

TEST(UrlTest, DefaultPort) {
  auto r1 = Url::parse("http://localhost/api");
  ASSERT_TRUE(r1.is_ok());
  EXPECT_EQ(std::move(r1).unwrap().port_num(), 80);

  auto r2 = Url::parse("https://localhost/api");
  ASSERT_TRUE(r2.is_ok());
  EXPECT_EQ(std::move(r2).unwrap().port_num(), 443);
}

TEST(UrlTest, MoveSemantics) {
  auto r = Url::parse("http://example.com/path");
  ASSERT_TRUE(r.is_ok());
  Url u = std::move(r).unwrap();

  Url moved = std::move(u);
  EXPECT_STREQ(moved.scheme().c_str(), "http");
  EXPECT_STREQ(moved.host().c_str(), "example.com");
  EXPECT_STREQ(moved.path().c_str(), "/path");
}
