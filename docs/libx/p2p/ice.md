# ICE Agent — `ice_agent.h`

## Overview

`xIceAgent` uses [Interactive Connectivity Establishment](https://datatracker.ietf.org/doc/html/rfc8445) (ICE) to establish a UDP path between peers.

- **Candidate gathering** — Enumerates local network interfaces (host candidates), queries STUN servers (server-reflexive candidates), and optionally allocates TURN relays (relay candidates).
- **Connectivity checks** — Performs STUN Binding request/response exchanges on all candidate pairs to find working paths.
- **Nomination** — Selects the best candidate pair for data transport (aggressive nomination in controlling mode).
- **Data transport** — Sends and receives application data over the nominated pair. A relayed pair uses TURN Send and Data indications.
- **Keepalive** — Sends a STUN Binding request on the selected path every 15 seconds. Each request includes MESSAGE-INTEGRITY and a trailing FINGERPRINT so a browser can distinguish it from DTLS traffic. Applications that need a deadline for detecting an unresponsive peer should set their own timeout.

## Header

```c
#include <x/p2p/ice_agent.h>
```

## States

Start sending when the state callback reports `Connected`. A nominated pair is already available at that point.

| State | Value | Description |
| --- | --- | --- |
| `xIceState_New` | 0 | Initial state, no activity yet |
| `xIceState_Gathering` | 1 | Gathering local candidates (host / srflx / relay) |
| `xIceState_Checking` | 2 | Performing connectivity checks on candidate pairs |
| `xIceState_Connected` | 3 | At least one valid pair found |
| `xIceState_Completed` | 4 | All checks done, nominated pair selected |
| `xIceState_Failed` | 5 | All checks failed, no valid pair |
| `xIceState_Closed` | 6 | Agent has been shut down |

## Roles

| Role | Value | Description |
| --- | --- | --- |
| `xIceRole_Controlling` | 0 | Initiates nomination (sends USE-CANDIDATE) |
| `xIceRole_Controlled` | 1 | Accepts nomination from the controlling agent |

## Configuration

```c
struct xIceConf {
    xIceRole     role;           // Controlling or Controlled
    bool         enable_ipv6;    // Enable IPv6 candidates (default: false)

    const char  *stun_server;    // STUN server "host:port" (or NULL)
    int          port_predict_count; // Predicted ports per host (0 uses 5, up to 10)
    const char  *turn_server;    // TURN server "host:port" (or NULL)
    const char  *turn_username;  // TURN long-term credential username
    const char  *turn_password;  // TURN long-term credential password

    xIceOnStateChange on_state_change;  // State change callback
    xIceOnCandidate   on_candidate;     // New candidate callback
    xIceOnData        on_data;          // Data received callback
    void             *ctx;              // Forwarded to all callbacks
};
```

## Callbacks

### xIceOnStateChange

```c
typedef void (*xIceOnStateChange)(xIceAgent agent, xIceState state, void *arg);
```

Called when the agent transitions to a new state. Use this to detect when the connection is established (`Connected` / `Completed`) or has failed.

### xIceOnCandidate

```c
typedef void (*xIceOnCandidate)(xIceAgent agent, const char *candidate_sdp, void *arg);
```

Called when a new local candidate is gathered. The borrowed `candidate_sdp` line includes `a=candidate:` and a trailing `\r\n`. Copy it inside the callback to retain it. When `candidate_sdp` is `NULL`, gathering is complete (end-of-candidates signal).

### xIceOnData

```c
typedef void (*xIceOnData)(xIceAgent agent, const uint8_t *data, size_t len, void *arg);
```

Called when application data is received on the nominated pair. The data buffer is valid only for the duration of the callback.

## API Reference

### Lifecycle

| Function | Description |
| --- | --- |
| `xIceAgentCreate(conf)` | Create a new ICE agent. Copies server addresses and credentials and generates random ice-ufrag/ice-pwd. Returns `NULL` on failure. |
| `xIceAgentDestroy(agent)` | Destroy the agent, close sockets, cancel timers. Safe to call with `NULL`. |

### Gathering

| Function | Description |
| --- | --- |
| `xIceAgentSetRelayOnly(agent, enabled)` | Set the candidate policy before gathering. A later change returns `xErrno_InvalidState`. |
| `xIceAgentGather(agent)` | Start candidate gathering. Enumerates interfaces, sends STUN/TURN requests. Candidates reported via `on_candidate`. |

By default, direct candidates have higher priority and a TURN relay provides a fallback. For relay-only operation, supply `turn_server` as `host:port` with `turn_username` and `turn_password`, then call `xIceAgentSetRelayOnly(agent, true)` before gathering. The agent advertises only relay candidates and routes connectivity checks and data through TURN. Its local socket still communicates with the TURN server. Configure the other endpoint separately if it must also use a relay.

The TURN username and password each accept up to 127 bytes. The client renews its allocation at 80% of the lifetime returned by the server. Remote candidates on the same IP address share one permission, even across ports. Each permission has a 240-second renewal timer and at most one outstanding request. A stale nonce can trigger one immediate retry per renewal.

### SDP Exchange

| Function | Description |
| --- | --- |
| `xIceAgentCreateOffer(agent)` | Generate an SDP offer string. Caller must `free()` the result. |
| `xIceAgentCreateAnswer(agent)` | Generate an SDP answer string. Caller must `free()` the result. |
| `xIceAgentSetRemoteDescription(agent, sdp)` | Parse remote SDP (ice-ufrag, ice-pwd, candidates) and start connectivity checks. |
| `xIceAgentAddRemoteCandidate(agent, sdp)` | Add a single remote candidate (Trickle ICE). |

### Data Transport

| Function | Description |
| --- | --- |
| `xIceAgentSend(agent, data, len)` | Send data through the nominated pair. Only valid in `Connected` or `Completed` state. |

## Candidate Types

| Type | Priority Pref | Description |
| --- | --- | --- |
| `host` | 126 | Direct local interface address |
| `srflx` | 100 | Server-reflexive (public address from STUN) |
| `prflx` | 110 | Peer-reflexive (discovered during checks) |
| `relay` | 5 | TURN relay address |

Priority is computed per RFC 8445 §5.1.2.1:

```text
priority = (2^24) × type_pref + (2^8) × local_pref + (256 - component_id)
```

## ICE Lifecycle Flow

```mermaid
sequenceDiagram
    participant App as Application
    participant A as Agent A (Controlling)
    participant B as Agent B (Controlled)
    participant STUN as STUN Server

    App->>A: xIceAgentCreate(conf)
    App->>B: xIceAgentCreate(conf)
    App->>A: xIceAgentGather()
    App->>B: xIceAgentGather()

    A->>STUN: STUN Binding Request
    B->>STUN: STUN Binding Request
    STUN-->>A: Binding Response (srflx addr)
    STUN-->>B: Binding Response (srflx addr)

    A-->>App: on_candidate(host), on_candidate(srflx), on_candidate(NULL)
    B-->>App: on_candidate(host), on_candidate(srflx), on_candidate(NULL)

    App->>A: offer = xIceAgentCreateOffer()
    App->>B: xIceAgentSetRemoteDescription(offer)
    App->>B: answer = xIceAgentCreateAnswer()
    App->>A: xIceAgentSetRemoteDescription(answer)

    A->>B: STUN Binding Request + USE-CANDIDATE
    B-->>A: Binding Response

    A-->>App: on_state_change(Connected)
    B-->>App: on_state_change(Connected)

    App->>A: xIceAgentSend("Hello!")
    A->>B: UDP data
    B-->>App: on_data("Hello!")
```

## Local verification

The ICE loopback test exchanges descriptions and messages between two agents. Run it from the repository root with tests enabled.

```sh
cmake --build build --target xp2p_test
./build/libx/x/p2p/xp2p_test --gtest_filter='IceAgentTest.FullLocalLoopback:IceAgentTest.TrickleIceAddCandidate'
```

To include a local TURN service, set `XICE_TEST_TURN_SERVER`, `XICE_TEST_TURN_USERNAME` and `XICE_TEST_TURN_PASSWORD` in the test environment, then run the same binary with `--gtest_filter='IceAgentTest.*Relay*'`. Two relay-only agents exchange SDP and send datagrams in both directions through that server. The [browser file sharing example](../../libxpp/p2p.md#direct-connections-and-turn) uses its own `XPP_TURN_*` settings.

## Protocol Constants

| Constant | Value | Description |
| --- | --- | --- |
| `XICE_GATHER_TIMEOUT_MS` | 5000 | Candidate gathering timeout |
| `XICE_CHECK_TIMEOUT_MS` | 10000 | Connectivity check timeout |
| `XICE_CHECK_PACING_MS` | 50 | Check pacing interval |
| `XICE_CONSENT_INTERVAL_MS` | 15000 | STUN Binding keepalive interval |
| `XICE_MAX_CANDIDATES` | 512 | Max candidates in each local or remote list |
| `XICE_MAX_PAIRS` | 1536 | Max candidate pairs |
| `XSTUN_INITIAL_RTO_MS` | 500 | Initial STUN retransmission timeout |
| `XSTUN_MAX_RETRANSMITS` | 7 | Max STUN retransmissions |
