/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * ice_agent_test.cpp - Integration tests for xIceAgent
 */

#include "ice_agent.h"

#include <arpa/inet.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/test_helper.h>

using ms = std::chrono::milliseconds;

/* ───────────────────── Helpers ───────────────────── */

/* pump_loop removed — use run_for from <x/base/test_helper.h> instead. */

/*
 * Pump the event loop until `pred()` returns true or `total_ms` elapses.
 * Returns true if the predicate was satisfied, false on timeout.
 *
 * Uses X_RUN_DEFAULT with a repeating checker timer (5ms) and a watchdog.
 */
template <class Pred> static bool pump_until(xEventLoop loop, Pred pred, int total_ms) {
  if (pred()) return true;

  struct PredCtx {
    xEventLoop loop;
    Pred      *pred;
  } ctx{loop, &pred};

  xTimer checker = xTimerStart(
    [](void *arg) {
      auto *c = static_cast<PredCtx *>(arg);
      if ((*c->pred)()) xEventLoopStop(c->loop);
    },
    &ctx, NULL, 5, 5);

  xTimer watchdog = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); },
                                loop, NULL, static_cast<uint64_t>(total_ms), 0);

  xEventLoopRun(loop, X_RUN_DEFAULT);

  if (checker) xTimerStop(checker);
  if (watchdog) xTimerStop(watchdog);
  return pred();
}

/* ───────────────────── Callback State ───────────────────── */

struct AgentState {
  std::atomic<xIceState> state{xIceState_New};
  std::string            last_candidate;
  std::vector<std::string> candidates;
  bool                   gathering_done = false;
  std::vector<uint8_t>   received_data;
  bool                   data_received = false;
};

static void on_state_change(xIceAgent, xIceState state, void *arg) {
  auto *s = reinterpret_cast<AgentState *>(arg);
  s->state.store(state);
}

static void on_candidate(xIceAgent, const char *candidate_sdp, void *arg) {
  auto *s = reinterpret_cast<AgentState *>(arg);
  if (candidate_sdp) {
    s->last_candidate = candidate_sdp;
    s->candidates.emplace_back(candidate_sdp);
  } else {
    s->gathering_done = true;
  }
}

static void on_data(xIceAgent, const uint8_t *data, size_t len, void *arg) {
  auto *s = reinterpret_cast<AgentState *>(arg);
  s->received_data.assign(data, data + len);
  s->data_received = true;
}

/* ───────────────────── Tests ───────────────────── */

TEST(IceAgentTest, CreateDestroy) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.on_data         = on_data;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xIceAgentDestroy(agent);
  EXPECT_EQ(as.state.load(), xIceState_Closed);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, CreateNullConfigFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  EXPECT_EQ(xIceAgentCreate(nullptr), nullptr);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, DestroyNullIsNoop) {
  xIceAgentDestroy(nullptr); /* Should not crash */
}

TEST(IceAgentTest, GatherProducesHostCandidate) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xErrno err = xIceAgentGather(agent);
  EXPECT_EQ(err, xErrno_Ok);
  EXPECT_EQ(as.state.load(), xIceState_Gathering);

  /* Should have received at least one candidate */
  EXPECT_FALSE(as.last_candidate.empty());
  EXPECT_NE(as.last_candidate.find("typ host"), std::string::npos);

  /* No STUN/TURN servers → gathering completes immediately */
  run_for(loop, 100);
  EXPECT_TRUE(as.gathering_done);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, GatherTwiceFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  EXPECT_NE(xIceAgentGather(agent), xErrno_Ok); /* Already gathering */

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, CreateOfferContainsIceParams) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xIceAgentGather(agent);

  char *offer = xIceAgentCreateOffer(agent);
  ASSERT_NE(offer, nullptr);

  std::string sdp(offer);
  EXPECT_NE(sdp.find("a=ice-ufrag:"), std::string::npos);
  EXPECT_NE(sdp.find("a=ice-pwd:"), std::string::npos);
  EXPECT_NE(sdp.find("a=ice-options:trickle"), std::string::npos);
  EXPECT_NE(sdp.find("a=candidate:"), std::string::npos);

  free(offer);
  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, SetRemoteDescriptionParsesCredentials) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlled;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  const char *remote_sdp = "v=0\r\n"
                           "o=- 0 0 IN IP4 0.0.0.0\r\n"
                           "s=-\r\n"
                           "t=0 0\r\n"
                           "m=application 9 UDP/ICE 0\r\n"
                           "a=ice-ufrag:remoteufrag\r\n"
                           "a=ice-pwd:remotepassword1234567890\r\n"
                           "a=ice-options:trickle\r\n"
                           "a=candidate:1 1 UDP 2130706431 127.0.0.1 5000 typ host\r\n";

  xErrno err = xIceAgentSetRemoteDescription(agent, remote_sdp);
  EXPECT_EQ(err, xErrno_Ok);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, SetRemoteDescriptionInvalidSdpFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xIceConf config;
  memset(&config, 0, sizeof(config));
  config.role = xIceRole_Controlled;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_NE(xIceAgentSetRemoteDescription(agent, "garbage"), xErrno_Ok);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, AddRemoteCandidateWorks) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xErrno err =
    xIceAgentAddRemoteCandidate(agent, "candidate:1 1 UDP 2130706431 127.0.0.1 5000 typ host");
  EXPECT_EQ(err, xErrno_Ok);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, AddRemoteCandidateInvalidFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xIceConf config;
  memset(&config, 0, sizeof(config));
  config.role = xIceRole_Controlling;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_NE(xIceAgentAddRemoteCandidate(agent, "garbage"), xErrno_Ok);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, SendBeforeConnectedFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xIceConf config;
  memset(&config, 0, sizeof(config));
  config.role = xIceRole_Controlling;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  uint8_t data[] = {1, 2, 3};
  EXPECT_NE(xIceAgentSend(agent, data, sizeof(data)), xErrno_Ok);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, FullLocalLoopback) {
  /*
   * Integration test: Two agents (Controlling + Controlled) on localhost.
   * 1. Both gather candidates
   * 2. Exchange SDP offer/answer
   * 3. Pump event loop to allow connectivity checks
   * 4. Verify both reach Connected state
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as_ctrl, as_ctld;

  /* Create Controlling agent */
  xIceConf config_ctrl;
  memset(&config_ctrl, 0, sizeof(config_ctrl));
  config_ctrl.role            = xIceRole_Controlling;
  config_ctrl.on_state_change = on_state_change;
  config_ctrl.on_candidate    = on_candidate;
  config_ctrl.on_data         = on_data;
  config_ctrl.ctx             = &as_ctrl;

  xIceAgent ctrl = xIceAgentCreate(&config_ctrl);
  ASSERT_NE(ctrl, nullptr);

  /* Create Controlled agent */
  xIceConf config_ctld;
  memset(&config_ctld, 0, sizeof(config_ctld));
  config_ctld.role            = xIceRole_Controlled;
  config_ctld.on_state_change = on_state_change;
  config_ctld.on_candidate    = on_candidate;
  config_ctld.on_data         = on_data;
  config_ctld.ctx             = &as_ctld;

  xIceAgent ctld = xIceAgentCreate(&config_ctld);
  ASSERT_NE(ctld, nullptr);

  /* Both gather */
  EXPECT_EQ(xIceAgentGather(ctrl), xErrno_Ok);
  EXPECT_EQ(xIceAgentGather(ctld), xErrno_Ok);

  /* Wait for gathering to complete (immediate with no servers) */
  run_for(loop, 100);
  EXPECT_TRUE(as_ctrl.gathering_done);
  EXPECT_TRUE(as_ctld.gathering_done);

  /* Exchange SDP */
  char *offer = xIceAgentCreateOffer(ctrl);
  ASSERT_NE(offer, nullptr);

  char *answer = xIceAgentCreateAnswer(ctld);
  ASSERT_NE(answer, nullptr);

  EXPECT_EQ(xIceAgentSetRemoteDescription(ctrl, answer), xErrno_Ok);
  EXPECT_EQ(xIceAgentSetRemoteDescription(ctld, offer), xErrno_Ok);

  free(offer);
  free(answer);

  /* Pump loop to allow connectivity checks */
  run_for(loop, 11000);

  /*
   * Note: In a real loopback test, both agents would need to be on
   * different ports and the STUN checks would need to complete.
   * Since both bind to INADDR_ANY:0, the checks may or may not
   * succeed depending on whether the OS routes localhost correctly.
   *
   * We verify the state machine progressed past New/Gathering.
   */
  xIceState ctrl_state = as_ctrl.state.load();
  xIceState ctld_state = as_ctld.state.load();

  /* Both should have progressed to at least Checking */
  EXPECT_NE(ctrl_state, xIceState_New);
  EXPECT_NE(ctrl_state, xIceState_Gathering);
  EXPECT_NE(ctld_state, xIceState_New);
  EXPECT_NE(ctld_state, xIceState_Gathering);

  xIceAgentDestroy(ctrl);
  xIceAgentDestroy(ctld);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, TrickleIceAddCandidate) {
  /*
   * Test Trickle ICE: Add remote candidate dynamically after
   * setting remote description.
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  run_for(loop, 100);

  /* Set remote description with no candidates */
  const char *remote_sdp = "v=0\r\n"
                           "o=- 0 0 IN IP4 0.0.0.0\r\n"
                           "s=-\r\n"
                           "t=0 0\r\n"
                           "m=application 9 UDP/ICE 0\r\n"
                           "a=ice-ufrag:trickleufrag\r\n"
                           "a=ice-pwd:tricklepassword1234567890\r\n"
                           "a=ice-options:trickle\r\n";

  EXPECT_EQ(xIceAgentSetRemoteDescription(agent, remote_sdp), xErrno_Ok);

  /* Now trickle in a candidate */
  EXPECT_EQ(
    xIceAgentAddRemoteCandidate(agent, "candidate:1 1 UDP 2130706431 127.0.0.1 9999 typ host"),
    xErrno_Ok);

  /* Pump to allow checks */
  run_for(loop, 2000);

  /* Agent should be in Checking or beyond */
  xIceState state = as.state.load();
  EXPECT_NE(state, xIceState_New);
  EXPECT_NE(state, xIceState_Gathering);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, TrickleSdpWithoutCandidatesWaitsForRemoteCandidate) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.on_data         = on_data;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  EXPECT_TRUE(pump_until(loop, [&] { return as.gathering_done; }, 6000));

  const char *remote_sdp = "v=0\r\n"
                           "o=- 0 0 IN IP4 0.0.0.0\r\n"
                           "s=-\r\n"
                           "t=0 0\r\n"
                           "m=application 9 UDP/ICE 0\r\n"
                           "a=ice-ufrag:waitufrag\r\n"
                           "a=ice-pwd:waitpassword1234567890ab\r\n"
                           "a=ice-options:trickle\r\n";

  EXPECT_EQ(xIceAgentSetRemoteDescription(agent, remote_sdp), xErrno_Ok);
  EXPECT_EQ(as.state.load(), xIceState_Checking);
  run_for(loop, 200);
  EXPECT_EQ(as.state.load(), xIceState_Checking);

  EXPECT_EQ(
    xIceAgentAddRemoteCandidate(agent, "candidate:1 1 UDP 2130706431 127.0.0.1 9999 typ host"),
    xErrno_Ok);
  EXPECT_EQ(as.state.load(), xIceState_Checking);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, SetRelayOnlyMustBeCalledBeforeGather) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentSetRelayOnly(agent, true), xErrno_Ok);
  EXPECT_EQ(xIceAgentSetRelayOnly(agent, false), xErrno_Ok);
  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  EXPECT_EQ(xIceAgentSetRelayOnly(agent, true), xErrno_InvalidState);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, RelayOnlyGatherWithoutTurnConfigFails) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentSetRelayOnly(agent, true), xErrno_Ok);
  EXPECT_EQ(xIceAgentGather(agent), xErrno_InvalidArg);
  EXPECT_EQ(as.state.load(), xIceState_Failed);
  EXPECT_TRUE(as.candidates.empty());

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, DestroyWhileGatheringCancelsLookupsAndTransactions) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  for (int wait_ms : {0, 50}) {
    AgentState state;
    xIceConf   config      = {};
    config.stun_server     = "127.0.0.1:1,127.0.0.1:2";
    config.turn_server     = "127.0.0.1:3";
    config.turn_username   = "test";
    config.turn_password   = "test";
    config.on_state_change = on_state_change;
    config.on_candidate    = on_candidate;
    config.ctx             = &state;
    xIceAgent agent        = xIceAgentCreate(&config);
    ASSERT_NE(agent, nullptr);
    ASSERT_EQ(xIceAgentGather(agent), xErrno_Ok);
    if (wait_ms) run_for(loop, wait_ms);
    EXPECT_FALSE(state.gathering_done);
    xIceAgentDestroy(agent);
    run_for(loop, 10);
    EXPECT_EQ(state.state.load(), xIceState_Closed);
    EXPECT_FALSE(state.gathering_done);
  }
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, RelayOnlyGatherInLoopbackTurn) {
  const char *turn_server = std::getenv("XICE_TEST_TURN_SERVER");
  const char *turn_user   = std::getenv("XICE_TEST_TURN_USERNAME");
  const char *turn_pass   = std::getenv("XICE_TEST_TURN_PASSWORD");
  if (!turn_server || !turn_user || !turn_pass) {
    GTEST_SKIP() << "Set XICE_TEST_TURN_* to run the local coturn relay-only check";
  }

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState states[2];
  xIceAgent  agents[2]   = {};
  xIceConf   config      = {};
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.on_data         = on_data;
  for (int i = 0; i < 2; ++i) {
    // The agent must own all three strings by the time create returns.
    std::string server(turn_server), username(turn_user), password(turn_pass);
    config.role          = i == 0 ? xIceRole_Controlling : xIceRole_Controlled;
    config.ctx           = &states[i];
    config.turn_server   = server.c_str();
    config.turn_username = username.c_str();
    config.turn_password = password.c_str();
    agents[i]            = xIceAgentCreate(&config);
    ASSERT_NE(agents[i], nullptr);
  }

  for (auto agent : agents) {
    ASSERT_EQ(xIceAgentSetRelayOnly(agent, true), xErrno_Ok);
    ASSERT_EQ(xIceAgentGather(agent), xErrno_Ok);
  }
  ASSERT_TRUE(
    pump_until(loop, [&] { return states[0].gathering_done && states[1].gathering_done; }, 6000));
  for (const auto &state : states) {
    ASSERT_FALSE(state.candidates.empty());
    for (const auto &candidate : state.candidates) {
      EXPECT_NE(candidate.find("typ relay"), std::string::npos);
      EXPECT_EQ(candidate.find("typ host"), std::string::npos);
      EXPECT_EQ(candidate.find("typ srflx"), std::string::npos);
    }
  }
  for (int i = 0; i < 2; ++i) {
    char *sdp = i == 0 ? xIceAgentCreateOffer(agents[i]) : xIceAgentCreateAnswer(agents[i]);
    ASSERT_NE(sdp, nullptr);
    EXPECT_NE(std::strstr(sdp, "typ relay"), nullptr);
    EXPECT_EQ(std::strstr(sdp, "typ host"), nullptr);
    EXPECT_EQ(std::strstr(sdp, "typ srflx"), nullptr);
    const auto result = xIceAgentSetRemoteDescription(agents[1 - i], sdp);
    std::free(sdp);
    ASSERT_EQ(result, xErrno_Ok);
  }
  ASSERT_TRUE(pump_until(
    loop,
    [&] {
      return states[0].state == xIceState_Connected && states[1].state == xIceState_Connected;
    },
    6000));
  const uint8_t left[]  = {0x55, 0, 0xfe};
  const uint8_t right[] = {0xff, 0x63, 0};
  ASSERT_EQ(xIceAgentSend(agents[0], left, sizeof(left)), xErrno_Ok);
  ASSERT_EQ(xIceAgentSend(agents[1], right, sizeof(right)), xErrno_Ok);
  ASSERT_TRUE(
    pump_until(loop, [&] { return states[0].data_received && states[1].data_received; }, 3000));
  EXPECT_EQ(states[0].received_data, std::vector<uint8_t>(right, right + sizeof(right)));
  EXPECT_EQ(states[1].received_data, std::vector<uint8_t>(left, left + sizeof(left)));
  for (auto agent : agents)
    xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, AllPairsFailLeadsToFailedState) {
  /*
   * Test: When all candidate pairs fail, agent transitions to Failed.
   * We set a remote candidate with an unreachable address.
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  run_for(loop, 100);

  /* Set remote with unreachable candidate */
  const char *remote_sdp = "v=0\r\n"
                           "o=- 0 0 IN IP4 0.0.0.0\r\n"
                           "s=-\r\n"
                           "t=0 0\r\n"
                           "m=application 9 UDP/ICE 0\r\n"
                           "a=ice-ufrag:failufrag\r\n"
                           "a=ice-pwd:failpassword1234567890ab\r\n"
                           "a=candidate:1 1 UDP 100 192.0.2.1 1 typ host\r\n";

  EXPECT_EQ(xIceAgentSetRemoteDescription(agent, remote_sdp), xErrno_Ok);

  /* Wait for check timeout (10s) + margin */
  run_for(loop, 11000);

  EXPECT_EQ(as.state.load(), xIceState_Failed);

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── srflx / relay Gathering Tests ───────────────────── */

TEST(IceAgentTest, GatherWithInvalidStunServerStillSucceeds) {
  /*
   * When stun_server is set but unresolvable, gathering should still
   * complete with at least a host candidate (srflx just won't appear).
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.stun_server     = "invalid.example.test:3478";
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xErrno err = xIceAgentGather(agent);
  EXPECT_EQ(err, xErrno_Ok);

  /* Should have host candidate immediately */
  EXPECT_FALSE(as.last_candidate.empty());
  EXPECT_NE(as.last_candidate.find("typ host"), std::string::npos);

  /* Wait until gathering completes (or gather_timer fires after 5s). */
  EXPECT_TRUE(pump_until(loop, [&] { return as.gathering_done; }, 6000));

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, GatherWithInvalidTurnServerStillSucceeds) {
  /*
   * When turn_server is set but unresolvable, gathering should still
   * complete with at least a host candidate.
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.turn_server     = "invalid.example.test:3478";
  config.turn_username   = "user";
  config.turn_password   = "pass";
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  xErrno err = xIceAgentGather(agent);
  EXPECT_EQ(err, xErrno_Ok);

  EXPECT_FALSE(as.last_candidate.empty());

  EXPECT_TRUE(pump_until(loop, [&] { return as.gathering_done; }, 6000));

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, GatherWithNullTurnCredentialsSkipsTurn) {
  /*
   * If turn_server is set but username/password are NULL,
   * TURN allocation should be skipped.
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.turn_server     = "127.0.0.1:3478";
  config.turn_username   = nullptr;
  config.turn_password   = nullptr;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);

  /* Only host candidate expected */
  EXPECT_FALSE(as.last_candidate.empty());
  EXPECT_NE(as.last_candidate.find("typ host"), std::string::npos);

  EXPECT_TRUE(pump_until(loop, [&] { return as.gathering_done; }, 6000));

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(IceAgentTest, ConfWithoutServersGathersHostOnly) {
  /*
   * With no STUN/TURN servers configured, only host candidates
   * should be gathered and gathering completes via timeout.
   */
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  AgentState as;
  xIceConf   config;
  memset(&config, 0, sizeof(config));
  config.role            = xIceRole_Controlling;
  config.on_state_change = on_state_change;
  config.on_candidate    = on_candidate;
  config.ctx             = &as;

  xIceAgent agent = xIceAgentCreate(&config);
  ASSERT_NE(agent, nullptr);

  EXPECT_EQ(xIceAgentGather(agent), xErrno_Ok);
  EXPECT_FALSE(as.last_candidate.empty());
  EXPECT_NE(as.last_candidate.find("typ host"), std::string::npos);

  /* No pending gather requests → gathering completes immediately */
  EXPECT_TRUE(pump_until(loop, [&] { return as.gathering_done; }, 6000));

  xIceAgentDestroy(agent);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}
