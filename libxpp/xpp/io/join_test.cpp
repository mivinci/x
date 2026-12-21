#include <cstring>

#include <gtest/gtest.h>
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>

TEST(JoinTest, CombineSimplex) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto [reader, writer] = xpp::io::simplex(256);
  auto joined           = xpp::io::join(std::move(reader), std::move(writer));

  auto wrote = joined.write("hi", 2).await();
  ASSERT_TRUE(wrote.is_ok());
  EXPECT_EQ(*wrote, 2u);
  ASSERT_TRUE(joined.flush().await().is_ok());

  char buf[4];
  auto read = joined.read(buf, sizeof(buf)).await();
  ASSERT_TRUE(read.is_ok());
  ASSERT_EQ(*read, 2u);
  EXPECT_EQ(std::memcmp(buf, "hi", 2), 0);
}

TEST(JoinTest, ForwardsErrorsAndClosedPipe) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto [reader, writer] = xpp::io::simplex(16);
  auto joined           = xpp::io::join(std::move(reader), std::move(writer));
  auto invalid          = joined.read(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  joined.close();
  auto closed = joined.write("x", 1).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), xpp::io::ErrorKind::BrokenPipe);
  ASSERT_TRUE(joined.read(nullptr, 0).await().is_ok());
}
