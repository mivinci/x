/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_BT_TEST_HELPER_H
#define XPP_BT_TEST_HELPER_H

#include <algorithm>
#include <cstring>

#include <gtest/gtest.h>
#include <xpp/bt/client.h>
#include <xpp/event.h>

#include <x/bt/test_helper.h>

namespace {

struct StoreState {
  SampleFiles files;
  xpp::Bytes  checkpoint;
  bool        scan          = false;
  bool        publish_error = false;
  bool        close_error   = false;
  unsigned    published     = 0;
  unsigned    closed        = 0;
  unsigned    writes        = 0;
  unsigned    prepares      = 0;
};

class MemoryStore final : public xpp::bt::Storage {
public:
  explicit MemoryStore(xpp::Arc<StoreState> state) : m_state(std::move(state)) {}
  xpp::Promise<xpp::io::Result<xpp::bt::Prepared>>
  prepare(xpp::bt::Metainfo, xpp::Span<const uint8_t>, bool) override {
    ++m_state->prepares;
    xpp::bt::Prepared value;
    value.scan       = m_state->scan;
    value.persistent = true;
    value.checkpoint = m_state->checkpoint;
    return xpp::resolve(xpp::io::Result<xpp::bt::Prepared>(xpp::ok, std::move(value)));
  }
  xpp::Promise<xpp::io::Result<size_t>> read(xpp::bt::FileId file, uint64_t offset,
                                             xpp::Span<uint8_t> dst) override {
    auto  &input = m_state->files[file];
    size_t n     = std::min<size_t>(dst.size(), 777);
    if (offset >= input.size())
      n = 0;
    else
      n = std::min<size_t>(n, input.size() - offset);
    if (n) std::memcpy(dst.data(), input.data() + offset, n);
    return xpp::resolve(xpp::io::Result<size_t>(xpp::ok, n));
  }
  xpp::Promise<xpp::io::Result<size_t>> write(xpp::bt::FileId file, uint64_t offset,
                                              xpp::Span<const uint8_t> src) override {
    ++m_state->writes;
    auto  &output = m_state->files[file];
    size_t n      = std::min<size_t>(src.size(), 7001);
    output.write(static_cast<size_t>(offset), src.data(), n);
    return xpp::resolve(xpp::io::Result<size_t>(xpp::ok, n));
  }
  xpp::Promise<xpp::io::Result<void>> checkpoint(xpp::Bytes bytes) override {
    m_state->checkpoint = std::move(bytes);
    return xpp::resolve(xpp::io::Result<void>(xpp::ok));
  }
  xpp::Promise<xpp::io::Result<void>> publish() override {
    if (m_state->publish_error)
      return xpp::resolve(xpp::io::Result<void>(xpp::err, xpp::io::Error::from_errno(EIO)));
    ++m_state->published;
    return xpp::resolve(xpp::io::Result<void>(xpp::ok));
  }
  xpp::Promise<xpp::io::Result<void>> close() override {
    ++m_state->closed;
    if (m_state->close_error)
      return xpp::resolve(xpp::io::Result<void>(xpp::err, xpp::io::Error::from_errno(EIO)));
    return xpp::resolve(xpp::io::Result<void>(xpp::ok));
  }

private:
  xpp::Arc<StoreState> m_state;
};

inline xpp::bt::AddOptions memory(xpp::Arc<StoreState> files) {
  xpp::bt::AddOptions options;
  options.storage.reset(new MemoryStore(std::move(files)));
  return options;
}

inline xpp::bt::ClientBuilder local() {
  auto builder = xpp::bt::Client::builder();
  auto address = xpp::net::SocketAddr::parse("127.0.0.1:0");
  EXPECT_TRUE(address);
  builder.listen(*address);
  return builder;
}

inline xpp::Bytes torrent_bytes(const Sample &sample) {
  auto text = sample.torrent();
  return xpp::Bytes::from(text.data(), text.size());
}

inline void close_client(xpp::bt::Client &client) {
  client.close();
  auto closed = xpp::timeout(5000, client.closed()).await();
  ASSERT_TRUE(closed);
  ASSERT_TRUE(closed.unwrap());
}

inline void download_pair(xpp::bt::Client &seed, xpp::bt::Client &client,
                          xpp::bt::Transport transport) {
  Sample sample;
  auto   upload = xpp::Arc<StoreState>::make();
  upload->files = {{sample.a, sample.b}};
  upload->scan  = true;
  auto options  = memory(upload);
  options.seed  = true;
  auto data     = torrent_bytes(sample);
  auto source   = seed.add_torrent(data, std::move(options)).await();
  ASSERT_TRUE(source);
  auto seeded = xpp::timeout(5000, source->finished()).await();
  ASSERT_TRUE(seeded);
  ASSERT_TRUE(seeded.unwrap());
  auto addr = seed.listening().await();
  ASSERT_TRUE(addr);
  auto target = xpp::Arc<StoreState>::make();
  auto get    = memory(target);
  get.peers.push(xpp::bt::Peer(*addr, transport));
  auto download = client.add_torrent(data, std::move(get)).await();
  ASSERT_TRUE(download);
  auto result = xpp::timeout(5000, download->finished()).await();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  EXPECT_EQ(target->files, upload->files);
  EXPECT_EQ(download->stats().durable_bytes, 62000u);
  EXPECT_EQ(source->stats().wire_uploaded, 62000u);
  EXPECT_EQ(target->published, 1u);
  EXPECT_GT(target->writes, 3u);
  EXPECT_FALSE(target->checkpoint.empty());
  close_client(client);
  close_client(seed);
  EXPECT_EQ(target->closed, 1u);
  EXPECT_EQ(upload->closed, 1u);
}

} // namespace
#endif // XPP_BT_TEST_HELPER_H
