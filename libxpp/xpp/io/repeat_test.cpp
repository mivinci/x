#include <cstring>

#include <gtest/gtest.h>
#include <xpp/io/repeat.h>
#include <xpp/io/utils.h>

TEST(RepeatTest, SingleByte) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           r = xpp::io::repeat('X');
  char           c;
  auto           result = r.read(&c, 1).await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, 1u);
  EXPECT_EQ(c, 'X');
}

TEST(RepeatTest, MultiByte) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           r      = xpp::io::repeat('A');
  char           buf[8] = {};
  auto           result = r.read(buf, sizeof(buf)).await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, 8u);
  EXPECT_EQ(std::memcmp(buf, "AAAAAAAA", 8), 0);
}

TEST(RepeatTest, RejectsNullBufferOnlyWhenNonempty) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           r = xpp::io::repeat('Z');
  ASSERT_TRUE(r.read(nullptr, 0).await().is_ok());
  auto result = r.read(nullptr, 1).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);
}
