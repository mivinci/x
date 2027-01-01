/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XRTC_TEST_HOST_PRIVATE_H
#define XRTC_TEST_HOST_PRIVATE_H

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include <x/rtc/ice.h>

namespace rtc_test {

struct Datagram {
  xRtcAddress          source;
  xRtcAddress          destination;
  std::vector<uint8_t> bytes;
};

// Build the IPv4 Binding response independently of the protocol codec.
// Copy the cookie and transaction ID before returning the borrowed write.
inline std::array<uint8_t, 32> binding_reply(const xRtcIceWrite &write, const xRtcAddress &mapped) {
  std::array<uint8_t, 32> reply = {{1, 1, 0, 12}};
  std::memcpy(reply.data() + 4, write.data + 4, 16);
  reply[21] = 0x20;
  reply[23] = 8;
  reply[25] = 1;
  reply[26] = static_cast<uint8_t>(mapped.port >> 8) ^ reply[4];
  reply[27] = static_cast<uint8_t>(mapped.port) ^ reply[5];
  for (unsigned i = 0; i < 4; ++i)
    reply[28 + i] = mapped.ip[i] ^ reply[4 + i];
  return reply;
}

// A flow opens on outbound traffic only. Each UDP socket has its own mappings.
// Keep the mapping rule independent from address-and-port filtering on ingress.
class Nat {
public:
  enum class Mapping {
    Independent,
    PerDestination
  };

  Nat(uint8_t id, uint16_t first_port, Mapping mapping)
      : m_public{4, {198, 51, 100, id}, first_port, 0}, m_mapping(mapping) {}

  static xRtcAddress server(uint8_t id) {
    return {4, {203, 0, 113, id}, 3478, 0};
  }

  // Script just the next allocation for this socket. An outbound check
  // still has to open the flow before any inbound packet can pass.
  void assign(uint32_t endpoint, uint16_t port) {
    m_assigned_endpoint = endpoint;
    m_assigned_port     = port;
  }

  // Return the peer ports in the order in which outbound flows opened.
  std::vector<uint16_t> destinations(const Nat &peer) const {
    std::vector<uint16_t> ports;
    for (const auto &flow : m_flows)
      if (!std::memcmp(flow.remote.ip, peer.m_public.ip, 4)) ports.push_back(flow.remote.port);
    return ports;
  }

  bool send(const xRtcIceWrite &write, Datagram &packet) {
    const auto &remote = write.destination;
    // Both private networks use 192.0.2.0/24. Host traffic stays on its LAN.
    if (remote.ip[0] == 192 && remote.ip[1] == 0 && remote.ip[2] == 2) return false;
    auto mapped = mapping_for(write.endpoint, remote);
    if (same(remote, server(1)) || same(remote, server(2))) {
      auto response = binding_reply(write, mapped);
      packet        = {remote, mapped, {response.begin(), response.end()}};
    } else {
      packet = {mapped, remote, {write.data, write.data + write.size}};
    }
    return true;
  }

  uint32_t destination(const Datagram &packet) const {
    for (const auto &flow : m_flows)
      if (same(flow.mapped, packet.destination) && same(flow.remote, packet.source))
        return flow.endpoint;
    return 0;
  }

private:
  struct Flow {
    uint32_t    endpoint;
    xRtcAddress remote;
    xRtcAddress mapped;
  };

  static bool same(const xRtcAddress &a, const xRtcAddress &b) {
    return a.family == 4 && b.family == 4 && a.port == b.port && !std::memcmp(a.ip, b.ip, 4);
  }

  xRtcAddress mapping_for(uint32_t endpoint, const xRtcAddress &remote) {
    for (const auto &flow : m_flows)
      if (flow.endpoint == endpoint && same(flow.remote, remote)) return flow.mapped;
    auto mapped = m_public;
    if (m_mapping == Mapping::PerDestination)
      mapped.port = static_cast<uint16_t>(mapped.port + m_flows.size());
    else
      mapped.port = static_cast<uint16_t>(mapped.port + endpoint - 1);
    if (endpoint == m_assigned_endpoint) {
      mapped.port         = m_assigned_port;
      m_assigned_endpoint = 0;
    }
    m_flows.push_back({endpoint, remote, mapped});
    return mapped;
  }

  xRtcAddress       m_public;
  Mapping           m_mapping;
  std::vector<Flow> m_flows;
  uint32_t          m_assigned_endpoint = 0;
  uint16_t          m_assigned_port     = 0;
};

} // namespace rtc_test

#endif /* XRTC_TEST_HOST_PRIVATE_H */
