/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sim_replay_test.cpp - Simulation decision streams and journal files.
 */

#include <x/sim/replay.h>

#if X_SIMULATION

#include <stdlib.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <xpp/test.h>

namespace {

const uint64_t kSeed = UINT64_C(0xfedcba9876543210);

class SimReplay : public xpp::test::Fixture {
protected:
  void set_up() override {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    std::string path =
      std::string(scratch->to_c_string().unwrap().c_str()) + "/x-sim-journal-XXXXXX";
    int fd = mkstemp(&path[0]);
    ASSERT_GE(fd, 0);
    m_path = path;
    ASSERT_EQ(close(fd), 0);
    m_recording = xSimJournalCreate(kSeed);
    ASSERT_NE(m_recording, nullptr);
  }

  void tear_down() override {
    xSimJournalDestroy(m_recording);
    xSimJournalDestroy(m_replay);
    if (!m_path.empty()) EXPECT_EQ(std::remove(m_path.c_str()), 0);
  }

  xErrno load() {
    xSimJournalDestroy(m_replay);
    m_replay = nullptr;
    return xSimJournalLoad(m_path.c_str(), &m_replay);
  }

  bool write_bytes(const uint8_t *bytes, size_t size) {
    FILE *file = std::fopen(m_path.c_str(), "wb");
    if (!file) return false;
    size_t written = std::fwrite(bytes, 1, size, file);
    return std::fclose(file) == 0 && written == size;
  }

  std::string m_path;
  xSimJournal m_recording = nullptr;
  xSimJournal m_replay    = nullptr;
};

TEST_F(SimReplay, ReplaysSavedPrefixAcrossDomainsAndFullWidthBounds) {
  const uint64_t bounds[]    = {1, 2, 17, UINT64_MAX, (UINT64_C(1) << 63) + 1};
  const size_t   bound_count = sizeof(bounds) / sizeof(bounds[0]);
  const size_t   count       = 3 * bound_count * xSimDomain_Count;
  uint64_t       choices[count];

  auto choose = [&](xSimJournal journal, size_t i) {
    xSimDomain domain = static_cast<xSimDomain>(i % xSimDomain_Count);
    return xSimJournalChoose(journal, domain, kSeed + i, UINT64_MAX - i, kSeed ^ i,
                             bounds[i % bound_count]);
  };

  for (size_t i = 0; i < count; ++i) {
    choices[i] = choose(m_recording, i);
    EXPECT_LT(choices[i], bounds[i % bound_count]);
  }
  ASSERT_EQ(xSimJournalCount(m_recording), count);
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  choose(m_recording, count);
  EXPECT_EQ(xSimJournalCount(m_recording), count + 1);
  EXPECT_EQ(xSimJournalFinish(m_recording), xErrno_Ok);

  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalSeed(m_replay), kSeed);
  EXPECT_EQ(xSimJournalCount(m_replay), 0u);
  for (size_t i = 0; i < count; ++i) {
    ASSERT_EQ(choose(m_replay, i), choices[i]) << xSimJournalMessage(m_replay);
    ASSERT_EQ(xSimJournalCount(m_replay), i + 1);
  }
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);
  EXPECT_STREQ(xSimJournalMessage(m_replay), "");
}

TEST(SimJournal, DomainOrderAndForcedObservationsPreserveEachStream) {
  xSimJournal forward = xSimJournalCreate(0);
  ASSERT_NE(forward, nullptr);
  xSimJournal reverse = xSimJournalCreate(0);
  EXPECT_NE(reverse, nullptr);
  const unsigned rounds = 20;
  for (unsigned i = 0; i < rounds; ++i) {
    uint64_t draws[xSimDomain_Count];
    for (int d = 0; d < xSimDomain_Count; ++d)
      draws[d] = xSimJournalChoose(forward, d, i, 7, 8, UINT64_MAX);
    EXPECT_NE(draws[xSimDomain_Scheduler], draws[xSimDomain_Network]);
    for (int d = xSimDomain_Count - 1; d >= 0; --d) {
      EXPECT_EQ(xSimJournalChoose(reverse, d, i, 9, 10, 1), 0u);
      EXPECT_EQ(xSimJournalChoose(reverse, d, i, 7, 8, UINT64_MAX), draws[d]);
    }
  }
  EXPECT_EQ(xSimJournalCount(forward), rounds * xSimDomain_Count);
  EXPECT_EQ(xSimJournalCount(reverse), 2 * rounds * xSimDomain_Count);
  xSimJournalDestroy(forward);
  xSimJournalDestroy(reverse);
}

TEST_F(SimReplay, FirstMismatchedInputIsStickyEvenForForcedObservations) {
  xSimJournalChoose(m_recording, xSimDomain_Scheduler, 0, 0, 0, 1);
  xSimJournalChoose(m_recording, xSimDomain_Network, 2, 3, 4, 1);
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);

  struct Mismatch {
    const char *field;
    xSimDomain  domain;
    uint64_t    now_ns, tag, candidates, bound;
  };
  const Mismatch cases[] = {
    {"domain", xSimDomain_Fault, 2, 3, 4, 1},   {"now_ns", xSimDomain_Network, 12, 3, 4, 1},
    {"tag", xSimDomain_Network, 2, 13, 4, 1},   {"candidates", xSimDomain_Network, 2, 3, 14, 1},
    {"bound", xSimDomain_Network, 2, 3, 4, 11},
  };
  for (const Mismatch &test : cases) {
    SCOPED_TRACE(test.field);
    ASSERT_EQ(load(), xErrno_Ok);
    ASSERT_EQ(xSimJournalChoose(m_replay, xSimDomain_Scheduler, 0, 0, 0, 1), 0u);
    ASSERT_EQ(xSimJournalStatus(m_replay), xErrno_Ok);
    EXPECT_EQ(
      xSimJournalChoose(m_replay, test.domain, test.now_ns, test.tag, test.candidates, test.bound),
      0u);
    EXPECT_EQ(xSimJournalStatus(m_replay), xErrno_InvalidState);
    std::string first = xSimJournalMessage(m_replay);
    EXPECT_NE(first.find("decision 1"), std::string::npos);
    EXPECT_NE(first.find(test.field), std::string::npos);
    EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Network, 2, 3, 4, 1), 0u);
    EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Count, 0, 0, 0, 0), 0u);
    EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_InvalidState);
    EXPECT_EQ(xSimJournalSave(m_replay, m_path.c_str()), xErrno_InvalidState);
    EXPECT_EQ(xSimJournalCount(m_replay), 1u);
    EXPECT_EQ(xSimJournalMessage(m_replay), first);
  }
}

TEST_F(SimReplay, RejectsBothUnconsumedAndExtraDecisions) {
  xSimJournalChoose(m_recording, xSimDomain_Select, 0, 0, 0, 1);
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_InvalidState);
  EXPECT_NE(std::strstr(xSimJournalMessage(m_replay), "decision 0"), nullptr);
  xSimJournalChoose(m_replay, xSimDomain_Select, 0, 0, 0, 1);
  EXPECT_EQ(xSimJournalCount(m_replay), 0u);

  ASSERT_EQ(load(), xErrno_Ok);
  xSimJournalChoose(m_replay, xSimDomain_Select, 0, 0, 0, 1);
  ASSERT_EQ(xSimJournalStatus(m_replay), xErrno_Ok);
  EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Select, 0, 0, 0, 1), 0u);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_InvalidState);
  EXPECT_NE(std::strstr(xSimJournalMessage(m_replay), "decision 1"), nullptr);
  EXPECT_EQ(xSimJournalCount(m_replay), 1u);
}

TEST_F(SimReplay, UsesRecordedValueInsteadOfRegeneratingFromSeed) {
  uint64_t draw = xSimJournalChoose(m_recording, xSimDomain_Application, 0, 0, 0, 2);
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  // The last eight bytes of a version 1 decision hold the little-endian value.
  FILE *file = std::fopen(m_path.c_str(), "r+b");
  ASSERT_NE(file, nullptr);
  EXPECT_EQ(std::fseek(file, -8, SEEK_END), 0);
  EXPECT_NE(std::fputc(static_cast<int>(1 - draw), file), EOF);
  ASSERT_EQ(std::fclose(file), 0);
  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Application, 0, 0, 0, 2), 1 - draw);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);
}

TEST_F(SimReplay, RejectsMalformedFilesAndCanRetry) {
  // A version 1 file with one decision and room for a trailing byte.
  uint8_t bytes[24 + 41 + 1] = {'X', 'S', 'I', 'M', 'J', 'N', 'L', 1};
  bytes[16]                  = 1; // count
  bytes[49]                  = 2; // bound
  bytes[57]                  = 1; // value
  const size_t size          = sizeof(bytes) - 1;
  ASSERT_TRUE(write_bytes(bytes, size));
  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Scheduler, 0, 0, 0, 2), 1u);
  ASSERT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);

  auto reject = [&](size_t length) {
    ASSERT_TRUE(write_bytes(bytes, length));
    EXPECT_EQ(load(), xErrno_InvalidArg);
    EXPECT_EQ(m_replay, nullptr);
  };
  for (size_t length = 0; length < size; ++length) {
    SCOPED_TRACE(length);
    reject(length);
  }
  reject(size + 1);

  const size_t offsets[] = {0, 7, 16, 24, 49, 57};
  for (size_t offset : offsets) {
    SCOPED_TRACE(offset);
    uint8_t saved = bytes[offset];
    bytes[offset] = offset == 49 ? 0 : 255;
    reject(size);
    bytes[offset] = saved;
  }
  std::memset(bytes + 16, 255, 8);
  reject(size);
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);
}

TEST_F(SimReplay, FileErrorsLeaveRecordingAvailableForRetry) {
  ASSERT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  uint64_t    draw    = xSimJournalChoose(m_recording, xSimDomain_Application, 0, 1, 2, 3);
  std::string invalid = m_path + "/missing";
  EXPECT_EQ(xSimJournalSave(m_recording, invalid.c_str()), xErrno_SysError);
  EXPECT_EQ(xSimJournalLoad(invalid.c_str(), &m_replay), xErrno_SysError);
  EXPECT_EQ(m_replay, nullptr);
  EXPECT_EQ(xSimJournalSave(m_recording, nullptr), xErrno_InvalidArg);
  EXPECT_EQ(xSimJournalLoad("", &m_replay), xErrno_InvalidArg);
  EXPECT_EQ(xSimJournalLoad(m_path.c_str(), nullptr), xErrno_InvalidArg);
  ASSERT_EQ(xSimJournalStatus(m_recording), xErrno_Ok);

  // A hard link retains the previous file across the retry, even after publication.
  std::string previous = m_path + ".previous";
  ASSERT_EQ(link(m_path.c_str(), previous.c_str()), 0);
  EXPECT_EQ(xSimJournalSave(m_recording, m_path.c_str()), xErrno_Ok);
  EXPECT_EQ(xSimJournalLoad(previous.c_str(), &m_replay), xErrno_Ok);
  EXPECT_EQ(std::remove(previous.c_str()), 0);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);

  ASSERT_EQ(load(), xErrno_Ok);
  EXPECT_EQ(xSimJournalChoose(m_replay, xSimDomain_Application, 0, 1, 2, 3), draw);
  EXPECT_EQ(xSimJournalFinish(m_replay), xErrno_Ok);
}

TEST(SimJournal, InvalidDomainOrZeroBoundStopsRecording) {
  const xSimDomain domains[] = {-1, xSimDomain_Count, xSimDomain_Fault};
  for (xSimDomain domain : domains) {
    xSimJournal journal = xSimJournalCreate(0);
    ASSERT_NE(journal, nullptr);
    uint64_t bound = domain == xSimDomain_Fault ? 0 : 1;
    EXPECT_EQ(xSimJournalChoose(journal, domain, 0, 0, 0, bound), 0u);
    EXPECT_EQ(xSimJournalStatus(journal), xErrno_InvalidArg);
    EXPECT_EQ(xSimJournalChoose(journal, xSimDomain_Fault, 0, 0, 0, 3), 0u);
    EXPECT_EQ(xSimJournalCount(journal), 0u);
    EXPECT_EQ(xSimJournalFinish(journal), xErrno_InvalidArg);
    xSimJournalDestroy(journal);
  }
}

} // namespace

#endif // X_SIMULATION
