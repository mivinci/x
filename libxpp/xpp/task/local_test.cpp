/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <tuple>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/promise/combinators.h>
#include <xpp/task/budget.h>
#include <xpp/task/local.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

TEST(TaskTest, LocalBindingsAreBranchScopedAndInheritedAtSubmission) {
  EventLoop        loop;
  WaitScope        wait(loop);
  task::Local<int> id;
  auto             gate      = async<void>();
  int              inherited = 0;
  bool             detached  = false;
  auto             parent    = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      return id.with(7, [&, group] {
        group.spawn(
          [&] { return std::move(gate.first).then([&] { inherited = id.get().unwrap(); }); });
        task::spawn([&] { detached = !id.get(); }).detach();
        return all(id.with(
                     9, [&] { return task::yield_now().then([&] { return id.get().unwrap(); }); }),
                                  id.with(
                     10, [&] { return task::yield_now().then([&] { return id.get().unwrap(); }); }))
          .then([&](std::tuple<int, int> values) {
            EXPECT_EQ(id.get().unwrap(), 7);
            return std::get<0>(values) + std::get<1>(values);
          });
      });
    });
  });
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(id.get());
  EXPECT_TRUE(detached);
  gate.second.resolve();
  EXPECT_EQ(parent.join().await(), 19);
  EXPECT_EQ(inherited, 7);
}

TEST(TaskTest, LocalBytesFreezeTheBoundSlice) {
  task::Local<Bytes> payload;
  Vec<uint8_t>       input;
  input.push(1);
  input.push(2);
  auto *alias = input.data();
  auto  bytes = Bytes::from(std::move(input));
  auto  bound = payload.with(bytes, [&] { return payload.get().unwrap(); });
  alias[0]    = 8;
  EXPECT_EQ(bound.await().data()[0], 1);
  EXPECT_FALSE(payload.get());
}

} // namespace
} // namespace xpp
