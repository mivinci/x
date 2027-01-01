/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_DRIVER_H
#define XPP_RTC_DRIVER_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/rtc/driver_io.h>
#include <xpp/rtc/types.h>
#include <xpp/scheduler.h>
#include <xpp/sys/internal.h>
#include <xpp/task/state.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/list.h>
#include <x/base/random.h>
#include <x/base/socket.h>
#include <x/base/trace.h>
#include <x/crypto/provider.h>
#include <x/rtc/ice.h>
#if X_SIMULATION
#include <x/sim/simulation.h>
#endif

namespace xpp {
namespace rtc {
namespace _ {

/// The adapter embeds Driver<Adapter> driver and attaches its Arc on the current
/// loop. Call drive() after each application input. Network methods take the
/// xRtcIce* arguments after the handle, using snake_case names. pump() takes
/// one event or application read (Ok), returns Again when idle, and routes
/// Gather, end of gathering and Release to gather(), gathered() and release().
/// close(status) starts native close. shutdown(status, cancelled) destroys the native owner.
/// notify() publishes snapshots and wakes consumers after all borrows end.
template <class Adapter> class Driver final : private xpp::_::LoopTask, private xpp::_::ReadyTask {
  using Ref  = Arc<Adapter>;
  using Lock = sys::_::Lock;

public:
  Driver() : owner(xpp::_::LoopState::get(xEventLoopCurrent())) {
    cancel = [](xpp::_::LoopTask *task) {
      static_cast<Driver *>(task)->stop(xErrno_Cancelled, true);
    };
    dispatch = [](xpp::_::ReadyTask *task, bool closing) {
      auto       &driver = *static_cast<Driver *>(task);
      Option<Ref> keep;
      {
        Lock lock(driver.m_gate);
        keep = driver.m_queued.take();
      }
      if (closing) return;
      XPP_TRY {
        driver.drive();
      }
      XPP_CATCH(...) {
        driver.stop(xErrno_SysError);
        xpp::_::LoopDispatch::callback_failed();
      }
    };
  }
  Driver(const Driver &)            = delete;
  Driver &operator=(const Driver &) = delete;

  Result<void> attach(const Ref &adapter, IceOptions options) {
    if (!here()) return err(error(ErrorKind::WrongLoop));
    if (m_alive) return err(error(ErrorKind::InvalidState));
    auto parsed = servers(options);
    if (!parsed) return err(parsed.unwrap_err());
    // Load provider configuration on the host side before any ICE transaction
    // or DTLS certificate operation enters the protocol.
    auto rc = xCryptoProviderInit();
    if (rc) return err(from_xerrno(rc));
    m_servers = std::move(parsed).unwrap();
    m_options = std::move(options);
    m_alive   = adapter;
    owner->track(this);
#if X_TRACING
    m_trace = xTraceCurrent();
    if (m_trace.sink) {
      xTraceRetain(m_trace);
      m_subject = xTraceNextId();
    }
#endif
    return ok;
  }

  bool here() const {
    return owner->is_current_loop();
  }
  uint64_t now() const {
    return owner->clock.now();
  }
  static xErrno random(uint8_t *out, size_t size) {
#if X_SIMULATION
    if (auto sim = xSimCurrent()) {
      // Virtual endpoints use the simulation journal for repeatable ICE
      // transactions. Real sockets always use the OS entropy source.
      auto tag = xSimNodeId(xSimCurrentNode());
      for (size_t i = 0; i < size; ++i)
        out[i] = static_cast<uint8_t>(xSimChoose(sim, xSimDomain_Application, tag, 256));
      return xSimJournalStatus(xSimDecisions(sim));
    }
#endif
    return xRandomBytes(out, size);
  }
#if X_TRACING
  void record(xTraceKind kind, uint64_t value) const {
    X_TRACE_AT(m_trace, kind, m_subject, value);
  }

  void observe(const IceStats &stats) {
    if (!m_trace.sink) return;
    if (stats.generation != m_round) {
      m_round  = stats.generation;
      m_checks = m_refreshes = 0;
    }
    if (m_checks != stats.checks_sent) record(xTraceKind_RtcCheck, stats.checks_sent);
    if (m_refreshes != stats.turn_refreshes)
      record(xTraceKind_RtcTurnRefresh, stats.turn_refreshes);
    if (m_consent_lost != stats.last_consent_lost && stats.last_consent_lost)
      record(xTraceKind_RtcConsentLost, stats.last_consent_lost);
    m_checks       = stats.checks_sent;
    m_refreshes    = stats.turn_refreshes;
    m_consent_lost = stats.last_consent_lost;
    if (stats.selected_path && stats.selected_path.unwrap().generation != m_selected) {
      m_selected = stats.selected_path.unwrap().generation;
      record(xTraceKind_RtcSelected, m_selected);
    }
  }
#endif
  size_t gather_errors() const {
    return m_gather_errors;
  }

  // Enqueued entries keep a reference independent of the registration.
  // The scheduler can return them after cancelling every tracked task.
  void schedule() {
    Lock lock(m_gate);
    enqueue();
  }

  void drive() {
    if (!here() || !m_alive) return;
    if (m_running) return schedule();
    auto keep = m_alive;
    bool closing, retired;
    {
      Lock lock(m_gate);
      closing = m_close_requested;
      retired = m_retired;
    }
    m_running = true;
    xErrno rc = advance(closing);
    if (rc && !m_closing) {
      // Terminal protocol errors can still leave a final TURN Refresh(0)
      // ready. Return the allocation before relinquishing the socket.
      m_closing = true;
      cancel_jobs();
      protocol().close(rc);
      for (size_t i = 0; i < m_endpoints.len(); ++i) {
        xRtcIceWrite packet;
        if (protocol().poll_write(now(), &packet)) break;
        auto status = send(packet);
        if (protocol().handle_write_result(now(), packet.id, status)) break;
      }
    }
    m_running = false;
    if (rc || retired || (m_closing && m_endpoints.empty())) {
      stop(rc);
      return;
    }
    protocol().notify();
  }

  /// May be called by a foreign thread. Only the owning loop closes sockets.
  void close() {
    request_close(false);
  }
  void retire() {
    request_close(true);
  }

  xErrno gather(uint64_t generation) {
    if (m_closing) return xErrno_Ok;
    cancel_jobs();
#if X_TRACING
    if (generation > 1) record(xTraceKind_RtcRestart, generation);
    record(xTraceKind_RtcGather, generation);
#endif
    m_gathering = generation;
    m_next_id   = 0;
    if (m_options.policy != IcePolicy::RelayOnly && !submit(nullptr)) return xErrno_NoMemory;
    for (const auto &server : m_servers)
      if (!submit(&server)) return xErrno_NoMemory;
    return finish_gather();
  }

  // Nomination or a protocol deadline can race with any external input.
  void gathered(uint64_t generation) {
    if (generation == m_gathering) cancel_jobs();
  }

  // ICE grants one small batch at a time. Copy the interface before growing
  // m_endpoints and leave the next grant entirely to the ICE checklist.
  xErrno bind_birthday(uint64_t generation, uint32_t base, uint32_t count) {
    if (m_closing) return xErrno_Ok;
    xRtcAddress address = {};
    for (const auto &ep : m_endpoints) {
      if (ep->generation != generation || ep->id != base || ep->failed || ep->relay) continue;
      address = ep->address;
      break;
    }
    if (!address.family) return xErrno_Ok;
    for (uint32_t i = 0; i < count; ++i) {
      auto rc = register_endpoint(address, nullptr, nullptr, generation);
      if (rc == xErrno_InvalidState || rc == xErrno_NotFound) break;
      if (rc) return gather_status(rc);
    }
    return xErrno_Ok;
  }

  void release(uint64_t generation, uint32_t id) {
    // ICE retires unselected endpoints in reverse registration order.
    for (size_t i = m_endpoints.len(); i-- > 0;) {
      auto &ep = *m_endpoints[i];
      if (ep.generation != generation || ep.id != id) continue;
      if (ep.connection && !ep.failed) {
        ep.drain_by = now() + m_options.gather_timeout_ms * uint64_t(1000000);
        if (ep.drain_stream(m_buffer, sizeof(m_buffer))) return;
      }
      m_endpoints.swap_remove(i);
      return;
    }
  }

  const xpp::_::LoopRef owner;

private:
  Adapter &protocol() {
    return *m_alive.as_deref();
  }

  void enqueue() {
    if (m_queued || !m_alive) return;
    m_queued = m_alive;
    if (!owner->enqueue(this)) m_queued = none;
  }

  void request_close(bool retire) {
    {
      Lock lock(m_gate);
      if (!m_alive) return;
      m_close_requested = true;
      if (retire) m_retired = true;
      if (!here()) {
        if (retire) m_cleanup.begin();
        enqueue();
        return;
      }
    }
    drive();
  }

  void stop(xErrno status, bool cancelled = false) {
    Option<Ref> keep;
    {
      Lock lock(m_gate);
      if (!m_alive) return;
      keep = m_alive.take();
      xListDel(static_cast<xpp::_::LoopTask *>(this));
    }
    disarm();
    cancel_jobs();
    m_endpoints.clear();
    // A protocol abort can also use xErrno_Cancelled. Only the loop's
    // cancellation callback should cancel the consumer's runtime task.
    keep.as_deref()->shutdown(status, cancelled);
#if X_TRACING
    record(xTraceKind_RtcClose, static_cast<uint64_t>(status));
    xTraceRelease(m_trace);
    m_trace = {};
#endif
    m_cleanup.finish();
    keep.as_deref()->notify();
  }

  static void ready(void *arg) {
    static_cast<Driver *>(arg)->schedule();
  }
  static void socket_event(xSocket socket, xEventMask mask, void *arg) {
    auto &driver = *static_cast<Driver *>(arg);
    for (const auto &ep : driver.m_endpoints) {
      if (ep->socket != socket) continue;
      ep->ready |= mask;
      driver.schedule();
      return;
    }
  }

  bool submit(const Server *server) {
#if X_SIMULATION
    if (!server && xSimCurrentNode()) {
      auto ip = net::Ipv4Addr::parse(xSimNodeIp(xSimCurrentNode()));
      if (!ip) return false;
      xRtcAddress address = {};
      address.family      = 4;
      std::memcpy(address.ip, ip->octets().data, 4);
      return add_endpoint(address, nullptr) == xErrno_Ok;
    }
#endif
    auto item = Arc<GatherRequest>::try_make(server, ready, this);
    if (!item || !m_jobs.try_push(std::move(item).unwrap())) return false;
    const auto &job = m_jobs.last().unwrap();
    job->start(job, m_options);
    return true;
  }
  void cancel_jobs() {
    m_gathering = 0;
    for (const auto &job : m_jobs)
      job->cancel();
    m_jobs.clear();
  }

  // A failure on one interface or server must leave other paths usable.
  xErrno gather_status(xErrno status) {
    if (status == xErrno_NoMemory) return status;
    if (status != xErrno_Ok) ++m_gather_errors;
    return xErrno_Ok;
  }

  xErrno add_endpoint(const xRtcAddress &address, const Server *server, xTcpConn conn = nullptr) {
    return gather_status(register_endpoint(address, server, conn, 0));
  }

  xErrno register_endpoint(const xRtcAddress &address, const Server *server, xTcpConn conn,
                           uint64_t birthday_generation) {
    auto          generation = birthday_generation ? birthday_generation : m_gathering;
    Own<Endpoint> ep(new (std::nothrow) Endpoint(generation, ++m_next_id));
    if (!ep) {
      xTcpConnClose(conn);
      return xErrno_NoMemory;
    }
    if (conn) {
      if (!ep->adopt(conn, socket_event, this) ||
          (!m_options.enable_ipv6 && ep->address.family == 6))
        return xErrno_SysError;
    } else {
      auto local = address;
      if (server && !is_loopback(address)) {
        local        = xRtcAddress{};
        local.family = address.family;
      }
      if (!ep->bind_udp(local, socket_event, this)) return xErrno_SysError;
    }
    ep->relay = server != nullptr;
    if (!m_endpoints.try_push(std::move(ep))) return xErrno_NoMemory;
    const auto &bound = *m_endpoints.last().unwrap();
    xErrno      rc;
    if (server) {
      xRtcIceRelay relay = {};
      relay.generation   = bound.generation;
      relay.endpoint     = bound.id;
      relay.stream       = conn != nullptr;
      relay.server       = conn ? bound.address : address;
      const auto &entry  = m_options.servers[server->index];
      copy_text(relay.username, entry.username);
      copy_text(relay.password, entry.password);
      rc = protocol().add_relay(now(), &relay);
    } else {
      auto kind =
        birthday_generation ? xRtcIceInputKind_BirthdayEndpoint : xRtcIceInputKind_Endpoint;
      xRtcIceInput input = {kind, bound.generation, bound.id, bound.address};
      rc                 = protocol().handle_event(now(), &input);
    }
    if (rc) m_endpoints.pop();
    return rc;
  }

  xErrno interfaces(const ifaddrs *list) {
    for (auto *item = list; item; item = item->ifa_next) {
      const auto *sa = item->ifa_addr;
      if (!sa || !(item->ifa_flags & IFF_UP)) continue;
      if (sa->sa_family != AF_INET && !(sa->sa_family == AF_INET6 && m_options.enable_ipv6))
        continue;
      auto addr =
        read_address(sa, sa->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
      if (!valid_ip(addr)) continue;
      if (is_loopback(addr)) {
        if (!m_options.include_loopback && !m_options.loopback_only) continue;
      } else if (m_options.loopback_only || (item->ifa_flags & IFF_LOOPBACK)) {
        continue;
      }
      if (addr.family == 6 && addr.ip[0] == 0xfe && (addr.ip[1] & 0xc0) == 0x80 && !addr.scope)
        addr.scope = if_nametoindex(item->ifa_name);
      bool duplicate = false;
      for (const auto &ep : m_endpoints) {
        const auto &other = ep->address;
        if (!ep->relay && ep->generation == m_gathering && other.family == addr.family &&
            other.scope == addr.scope && std::memcmp(other.ip, addr.ip, sizeof(addr.ip)) == 0)
          duplicate = true;
      }
      if (!duplicate) {
        auto rc = add_endpoint(addr, nullptr);
        if (rc) return rc;
      }
    }
    return xErrno_Ok;
  }

  xErrno resolved(GatherRequest &job) {
    if (job.status) return gather_status(job.status);
    if (!job.server) return interfaces(job.interfaces);
    if (job.connection) {
      auto conn      = job.connection;
      job.connection = nullptr;
      return add_endpoint({}, job.server, conn);
    }
    for (auto *node = job.addresses->addrs; node; node = node->next) {
      auto address = read_address(reinterpret_cast<sockaddr *>(&node->addr), node->addrlen);
      if (!valid_address(address) || (!m_options.enable_ipv6 && address.family == 6)) continue;
      xErrno rc;
      if (job.server->url.scheme == IceUrl::Scheme::Turn) {
        rc = add_endpoint(address, job.server);
      } else {
        xRtcIceInput input = {xRtcIceInputKind_StunServer, m_gathering, 0, address};
        rc                 = gather_status(protocol().handle_event(now(), &input));
      }
      if (rc) return rc;
    }
    return xErrno_Ok;
  }

  xErrno finish_gather() {
    if (!m_gathering) return xErrno_Ok;
    for (size_t i = 0; i < m_jobs.len();) {
      if (m_jobs[i]->status == xErrno_Pending) {
        ++i;
        continue;
      }
      auto job = m_jobs.swap_remove(i);
      auto rc  = resolved(*job);
      if (rc) return rc;
    }
    if (!m_jobs.empty()) return xErrno_Ok;
    xRtcIceInput input = {xRtcIceInputKind_GatherDone, m_gathering, 0, {}};
    m_gathering        = 0;
    return gather_status(protocol().handle_event(now(), &input));
  }

  xErrno event(const Endpoint &ep, xRtcIceInputKind kind) {
    xRtcIceInput input = {kind, ep.generation, ep.id, {}};
    auto         rc    = protocol().handle_event(now(), &input);
    return rc == xErrno_NotFound ? xErrno_Ok : rc;
  }

  xErrno receive(Endpoint &ep) {
    for (unsigned i = 0; i < 16; ++i) {
      xRtcAddress source;
      size_t      size;
      auto        rc = ep.receive(m_buffer, sizeof(m_buffer), source, size);
      if (rc == xErrno_Again) return xErrno_Ok;
      if (rc) {
        ep.failed = true;
        return xErrno_Ok;
      }
      rc = protocol().handle_read(now(), ep.generation, ep.id, &source, m_buffer, size);
      if (rc == xErrno_NotFound) return xErrno_Ok;
      if (rc && rc != xErrno_Again && rc != xErrno_InvalidArg) return rc;
    }
    // Edge-triggered sockets and decrypted TLS buffers may have more data.
    ep.ready |= ep.read_mask;
    schedule();
    return xErrno_Ok;
  }

  xErrno service_io() {
    for (size_t i = 0; i < m_endpoints.len();) {
      auto &ep   = *m_endpoints[i];
      auto  mask = ep.ready;
      ep.ready   = 0;
      if ((mask & ep.write_mask) && !ep.flush()) ep.failed = true;
      if (ep.drain_by) {
        if (ep.failed || ep.drain_by <= now() || !ep.drain_stream(m_buffer, sizeof(m_buffer))) {
          m_endpoints.swap_remove(i);
          continue;
        }
      } else {
        if (ep.blocked && !ep.write_mask && !ep.failed) {
          ep.blocked = false;
          auto rc    = event(ep, xRtcIceInputKind_Writable);
          if (rc) return rc;
        }
        if (!m_closing && (mask & ep.read_mask) && !ep.failed) {
          auto rc = receive(ep);
          if (rc) return rc;
        }
        if (ep.failed) {
          auto rc = event(ep, xRtcIceInputKind_EndpointClosed);
          if (rc) return rc;
          m_endpoints.swap_remove(i);
          continue;
        }
      }
      ++i;
    }
    return xErrno_Ok;
  }

  xErrno send(const xRtcIceWrite &packet) {
    for (auto &ep : m_endpoints) {
      if (ep->generation != packet.generation || ep->id != packet.endpoint || ep->drain_by)
        continue;
      auto rc = ep->submit(packet);
      if (ep->failed) schedule();
      return rc;
    }
    return xErrno_NotFound;
  }

  // PollWrite can itself advance time and emit events even on Again. Never
  // run another protocol operation between a borrow and its write result.
  xErrno pump() {
    for (unsigned n = 0; n < 128; ++n) {
      auto event_status = protocol().pump();
      if (event_status && event_status != xErrno_Again) return event_status;
      xRtcIceWrite packet;
      auto         rc = protocol().poll_write(now(), &packet);
      if (rc == xErrno_Again) {
        if (!event_status) continue;
        rc = protocol().pump();
        if (rc == xErrno_Again) return xErrno_Ok;
      } else if (!rc) {
        auto status = send(packet);
        rc          = protocol().handle_write_result(now(), packet.id, status);
      }
      if (rc) return rc;
    }
    schedule();
    return xErrno_Ok;
  }

  void disarm() {
    if (m_alarm) xTimerStop(m_alarm);
    m_alarm    = nullptr;
    m_deadline = UINT64_MAX;
  }
  static void timer(void *arg) {
    auto &driver      = *static_cast<Driver *>(arg);
    driver.m_alarm    = nullptr;
    driver.m_deadline = UINT64_MAX;
    driver.schedule();
  }
  xErrno arm() {
    uint64_t deadline = m_close_deadline;
    if (!m_closing) {
      auto rc = protocol().poll_timeout(&deadline);
      if (rc == xErrno_Again)
        deadline = UINT64_MAX;
      else if (rc)
        return rc;
    }
    for (const auto &ep : m_endpoints)
      if (ep->drain_by) deadline = std::min(deadline, ep->drain_by);
    if (deadline == m_deadline) return xErrno_Ok;
    disarm();
    if (deadline == UINT64_MAX) return xErrno_Ok;
    m_alarm = xTimerStartManagedAt(timer, this, nullptr, deadline);
    if (!m_alarm) return xErrno_NoMemory;
    m_deadline = deadline;
    return xErrno_Ok;
  }

  xErrno advance(bool closing) {
    if (closing && !m_closing) {
      m_closing        = true;
      m_close_deadline = now() + m_options.gather_timeout_ms * uint64_t(1000000);
      cancel_jobs();
      auto rc = protocol().close(xErrno_Ok);
      if (rc) return rc;
    }
    if (m_closing && now() >= m_close_deadline) {
      // Once all final writes are flushed, a silent server can only delay EOF.
      for (const auto &ep : m_endpoints)
        if (!ep->drain_by || ep->write_mask) return xErrno_Timeout;
      m_endpoints.clear();
      return xErrno_Ok;
    }
    if (!m_closing) {
      uint64_t deadline;
      auto     rc = protocol().poll_timeout(&deadline);
      if (rc && rc != xErrno_Again) return rc;
      if (!rc && deadline <= now()) {
        rc = protocol().handle_timeout(now());
        if (rc) return rc;
      }
      rc = finish_gather();
      if (rc) return rc;
    }
    auto rc = service_io();
    if (!rc) rc = pump();
    return rc ? rc : arm();
  }

  // The gate only covers cross-thread posting and last-owner retirement.
  // All protocol and I/O state below it belongs exclusively to the loop.
  sys::_::Mutex       m_gate;
  Option<Ref>         m_alive;
  Option<Ref>         m_queued;
  xpp::_::TaskCleanup m_cleanup;
  bool                m_close_requested = false;
  bool                m_retired         = false;
#if X_TRACING
  xTraceContext m_trace        = {};
  uint64_t      m_subject      = 0;
  uint64_t      m_round        = 0;
  uint64_t      m_selected     = 0;
  uint64_t      m_consent_lost = 0;
  uint32_t      m_checks       = 0;
  uint32_t      m_refreshes    = 0;
#endif

  bool                    m_running        = false;
  bool                    m_closing        = false;
  xTimer                  m_alarm          = nullptr;
  uint64_t                m_deadline       = UINT64_MAX;
  uint64_t                m_close_deadline = UINT64_MAX;
  IceOptions              m_options;
  Vec<Server>             m_servers;
  Vec<Arc<GatherRequest>> m_jobs;
  Vec<Own<Endpoint>>      m_endpoints;
  uint64_t                m_gathering     = 0;
  uint32_t                m_next_id       = 0;
  size_t                  m_gather_errors = 0;
  uint8_t                 m_buffer[65535];
};

// Handles, active operations and streams share this lease. A closed()
// observer holds only the adapter, so it never prevents automatic release.
template <class Adapter> struct Lease {
  explicit Lease(const Arc<Adapter> &state) : state(state) {}
  ~Lease() {
    state->driver.retire();
  }
  Lease(const Lease &)                  = delete;
  Lease       &operator=(const Lease &) = delete;
  Arc<Adapter> state;
};

} // namespace _

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_DRIVER_H
