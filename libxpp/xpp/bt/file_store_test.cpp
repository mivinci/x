/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "test_helper.h"

#include <filesystem>

#include <xpp/bt/file_store.h>
#include <xpp/fs/file.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>

namespace {

class BtFiles : public xpp::test::Fixture {
protected:
  void set_up() override {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    const auto path = scratch->as_native();
    m_root          = std::filesystem::path(path.begin(), path.end());
  }

  xpp::bt::AddOptions options(xpp::net::SocketAddr addr) const {
    xpp::bt::AddOptions value;
    value.directory = xpp::PathBuf(m_root.c_str());
    value.peers.push(xpp::bt::Peer(addr));
    return value;
  }

  std::filesystem::path m_root;
};

TEST_F(BtFiles, NewSelectionPublishesOnlyRequestedFiles) {
  xpp::test::Runtime runtime(xpp::test::Clock::Real);
  auto               seed   = local().build();
  auto               client = local().build();
  ASSERT_TRUE(seed && client);
  Sample sample;
  auto   files = xpp::Arc<StoreState>::make();
  files->files = {{sample.a, sample.b}};
  files->scan  = true;
  auto upload  = memory(files);
  upload.seed  = true;
  auto data    = torrent_bytes(sample);
  auto source  = seed->add_torrent(data, std::move(upload)).await();
  ASSERT_TRUE(source);
  ASSERT_TRUE(source->finished().await());
  auto address = seed->listening().await();
  ASSERT_TRUE(address);

  auto initial = options(*address);
  initial.mode = xpp::bt::Mode::OnDemand;
  auto first   = client->add_torrent(data, std::move(initial)).await();
  ASSERT_TRUE(first);
  auto read = xpp::timeout(5000, first->read_at(1, 0, 100)).await();
  ASSERT_TRUE(read && read.unwrap());
  ASSERT_TRUE(first->pause().await());
  ASSERT_TRUE(first->remove().await());
  auto folder = m_root / "demo";
  EXPECT_FALSE(std::filesystem::exists(folder));

  auto selected = options(*address);
  selected.mode = xpp::bt::Mode::Selected;
  selected.files.push(1);
  auto second = client->add_torrent(data, std::move(selected)).await();
  ASSERT_TRUE(second);
  auto done = xpp::timeout(5000, second->finished()).await();
  ASSERT_TRUE(done && done.unwrap());
  EXPECT_FALSE(std::filesystem::exists(folder / "A"));
  auto path  = folder / "B";
  auto bytes = xpp::fs::read(path.c_str()).await();
  ASSERT_TRUE(bytes);
  ASSERT_EQ(bytes->len(), sample.b.size());
  EXPECT_EQ(std::memcmp(bytes->data(), sample.b.data(), sample.b.size()), 0);
  close_client(*client);
  close_client(*seed);
}

TEST_F(BtFiles, CompetingTargetSurvivesExclusivePublication) {
  xpp::test::Runtime runtime(xpp::test::Clock::Real);
  Sample             sample;
  auto               meta = xpp::bt::Metainfo::parse(torrent_bytes(sample));
  ASSERT_TRUE(meta);
  xpp::bt::_::FileStore store(xpp::PathBuf(m_root.c_str()));
  const uint8_t         selected[] = {1, 1};
  ASSERT_TRUE(store.prepare(*meta, {selected, 2}, false).await());
  unsigned index = 0;
  for (const auto *text : {&sample.a, &sample.b}) {
    const auto *data   = reinterpret_cast<const uint8_t *>(text->data());
    auto        result = store.write(index++, 0, {data, text->size()}).await();
    ASSERT_TRUE(result);
    ASSERT_EQ(*result, text->size());
  }
  auto path = m_root / "demo";
  ASSERT_TRUE(xpp::fs::write(path.c_str(), "mine", 4).await());
  auto published = store.publish().await();
  ASSERT_FALSE(published);
  auto saved = xpp::fs::read(path.c_str()).await();
  ASSERT_TRUE(saved);
  ASSERT_EQ(saved->len(), 4u);
  EXPECT_EQ(std::memcmp(saved->data(), "mine", 4), 0);
  ASSERT_TRUE(store.close().await());
}

} // namespace
