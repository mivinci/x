/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <x/sim/simulation.h>

#if X_SIMULATION

#include <arpa/inet.h>
#include <sys/socket.h>

#include <cerrno>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/net_io.h>
#include <x/base/scheduler.h>

namespace {

class SimEvent : public xpp::test::Fixture {
protected:
  void set_up() override {
    world = xSimCreate(10);
    ASSERT_NE(world, nullptr);
    ASSERT_EQ(xSimConfigure(world, xSimPolicy_RoundRobin, 0, 32), xErrno_Ok);
    auto node = xSimAddNode(world, "app", 1);
    ASSERT_NE(node, nullptr);
    loop = xSimNodeLoop(node, 0);
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void tear_down() override {
    if (loop) xEventLoopLeave();
    xSimDestroy(world);
  }

  xSim       world = nullptr;
  xEventLoop loop  = nullptr;
};

TEST_F(SimEvent, DrainedEdgeRearmsEvenWhenAnotherDescriptorIsReady) {
  struct Receiver {
    int          count      = 0;
    int          busy_count = 0;
    sockaddr_in  address{};
    xEventSource busy = nullptr;

    void send(int fd) {
      auto *to = reinterpret_cast<const sockaddr *>(&address);
      EXPECT_EQ(xNetSendTo(fd, "a", 1, 0, to, sizeof(address)), 1);
    }

    static void receive(int fd, xEventMask, void *arg) {
      auto &self = *static_cast<Receiver *>(arg);
      char  byte = 0;
      ASSERT_EQ(xNetRecv(fd, &byte, 1, 0), 1);
      EXPECT_EQ(byte, 'a');
      ASSERT_EQ(xNetRecv(fd, &byte, 1, 0), -1);
      EXPECT_EQ(errno, EAGAIN);
      if (++self.count != 1) return;
      // Round-robin delivers the next packet before servicing the other
      // descriptor. The intervening readiness scan must see this drain.
      ASSERT_EQ(xEventMod(self.busy, xEvent_Write), xErrno_Ok);
      self.send(fd);
    }
  } receiver;

  int data  = xNetSocket(AF_INET, SOCK_DGRAM, 0);
  int other = xNetSocket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(data, 0);
  ASSERT_GE(other, 0);
  receiver.address.sin_family      = AF_INET;
  receiver.address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  receiver.address.sin_port        = htons(7000);
  auto *address                    = reinterpret_cast<const sockaddr *>(&receiver.address);
  ASSERT_EQ(xNetBind(data, address, sizeof(receiver.address)), 0);
  auto source = xEventAdd(data, xEvent_Read, Receiver::receive, &receiver);
  ASSERT_NE(source, nullptr);
  receiver.busy = xEventAdd(
    other, 0,
    [](int, xEventMask, void *arg) {
      auto &self = *static_cast<Receiver *>(arg);
      ++self.busy_count;
      ASSERT_EQ(xEventMod(self.busy, 0), xErrno_Ok);
    },
    &receiver);
  ASSERT_NE(receiver.busy, nullptr);
  receiver.send(data);
  while (xSimStep(world, 0)) {}
  ASSERT_EQ(xSimFinish(world), xErrno_Ok) << xSimMessage(world);
  EXPECT_EQ(receiver.busy_count, 1);
  EXPECT_EQ(receiver.count, 2);
  EXPECT_EQ(xEventDel(source), xErrno_Ok);
  EXPECT_EQ(xEventDel(receiver.busy), xErrno_Ok);
  EXPECT_EQ(xNetClose(data), 0);
  EXPECT_EQ(xNetClose(other), 0);
}

TEST_F(SimEvent, SharedSchedulerRejectsWorkersFromAnotherWorld) {
  auto peer = xSimCreate(11);
  ASSERT_NE(peer, nullptr);
  auto             other     = xSimNodeLoop(xSimAddNode(peer, "app", 1), 0);
  auto             scheduler = xSchedulerCreate();
  xSchedulerWorker first = nullptr, second = nullptr;
  EXPECT_EQ(xSchedulerAttach(scheduler, loop, &first), xErrno_Ok);
  xEventLoopEnter(other);
  EXPECT_EQ(xSchedulerAttach(scheduler, other, &second), xErrno_InvalidContext);
  EXPECT_EQ(second, nullptr);
  xEventLoopLeave();
  EXPECT_EQ(xSchedulerDetach(first), xErrno_Ok);
  xSchedulerRelease(scheduler);
  xSimDestroy(peer);
}

} // namespace

#endif
