# xp2p — P2P Connectivity & WebRTC DataChannel

## Introduction

**xp2p** connects a C99 application to a browser or another native peer over WebRTC DataChannels. Use `xPeerConnection` for text and binary messages or `xIceAgent` for raw UDP datagrams. The application exchanges descriptions and ICE candidates over a signaling channel of its choice.

## How a connection works

1. ICE gathers local addresses, queries configured STUN or TURN servers and selects a working candidate pair.
2. DTLS authenticates the remote certificate against its SDP fingerprint. Select OpenSSL or mbedTLS at build time.
3. Both peers start SCTP over DTLS. Each DataChannel pairs an incoming and outgoing SCTP stream and negotiates ordering and reliability with DCEP.

Create, drive and release each peer on its event loop thread. The SCTP transport queues work from usrsctp's timer thread and dispatches application callbacks on the owning loop.

## Upgrading C applications

Rebuild applications and libraries that use `xIceSdp`, `xSctpTransportConf`, `xStunTxn` or `xTurnClient` together with xp2p. Their layouts changed. Zero-initialize configuration structs before setting fields. For ordered delivery, set `xDataChannelConf.ordered` to `true`.

Raw ICE descriptions can omit `a=sctp-port`. The decoder reports zero for an absent port. A WebRTC DataChannel description requires a valid SCTP port.

## Architecture

### High-Level: PeerConnection Stack

```mermaid
graph TD
    subgraph "Application"
        APP["User Application"]
    end

    subgraph "xPeerConnection"
        PC["xPeerConnection<br/>peer_connection.h"]
        DC["xDataChannelMgr / xDataChannel<br/>datachannel.h"]
        SCTP["xSctpTransport<br/>sctp_transport.h"]
        DTLS["xDtlsTransport<br/>dtls_transport.h"]
        ICE["xIceAgent<br/>ice_agent.h"]
    end

    subgraph "xbase"
        EV["xEventLoop<br/>event.h"]
    end

    APP --> PC
    PC --> DC
    DC --> SCTP
    SCTP --> DTLS
    DTLS --> ICE
    ICE --> EV

    style PC fill:#4a90d9,color:#fff
    style DC fill:#50b86c,color:#fff
    style SCTP fill:#f5a623,color:#fff
    style DTLS fill:#e74c3c,color:#fff
    style ICE fill:#9b59b6,color:#fff
```

### Protocol Stack

```text
┌─────────────────────────────┐
│       DataChannel (DCEP)    │  RFC 8832 — message framing
├─────────────────────────────┤
│       SCTP (usrsctp)        │  RFC 4960 — reliable/unreliable streams
├─────────────────────────────┤
│       DTLS 1.2              │  RFC 6347 — encryption
├─────────────────────────────┤
│       ICE (STUN/TURN)       │  RFC 8445 — NAT traversal
├─────────────────────────────┤
│       UDP                   │
└─────────────────────────────┘
```

### Low-Level: ICE Internals

```mermaid
graph TD
    subgraph "ICE Layer"
        ICE["xIceAgent<br/>ice_agent.h"]
        SDP["xIceSdp<br/>SDP Codec<br/>sdp.h"]
        TURN["xTurnClient<br/>TURN Client<br/>turn_client.h"]
        CHAN["xTurnChannel<br/>ChannelData Framing<br/>turn_channel.h"]
        TXN["xStunTxnMgr<br/>Transaction Manager<br/>stun_txn.h"]
        MSG["xStunMsg<br/>Message Codec<br/>stun_msg.h"]
        ATTR["xStunAttrWriter / xStunAttrIter<br/>Attribute Codec<br/>stun_attr.h"]
        CAND["xIceCandidate / xIcePair<br/>Candidate & Pair<br/>ice_candidate.h / ice_pair.h"]
        CRYPTO["xcrypto<br/>HMAC-SHA1 / CRC-32 / MD5"]
    end

    subgraph "xbase / xnet"
        EV["xEventLoop<br/>event.h"]
        SOCK["xSocket<br/>socket.h"]
    end

    ICE --> SDP
    ICE --> TURN
    ICE --> TXN
    ICE --> CAND
    TURN --> TXN
    TURN --> CHAN
    TXN --> MSG
    TXN --> ATTR
    TURN --> CRYPTO
    CAND --> CRYPTO
    ATTR --> CRYPTO
    ICE --> EV
    ICE --> SOCK
    TXN --> EV

    style ICE fill:#50b86c,color:#fff
    style SDP fill:#4a90d9,color:#fff
    style TURN fill:#e74c3c,color:#fff
    style TXN fill:#f5a623,color:#fff
    style MSG fill:#9b59b6,color:#fff
    style ATTR fill:#9b59b6,color:#fff
```

## Sub-Module Overview

| Header | Component | Description | Doc |
| --- | --- | --- | --- |
| `peer_connection.h` | `xPeerConnection` | WebRTC PeerConnection — orchestrates ICE + DTLS + SCTP + DataChannel | [pc.md](pc.md) |
| `datachannel.h` | `xDataChannel` / `xDataChannelMgr` | WebRTC DataChannel (DCEP, RFC 8832) over SCTP streams | [pc.md](pc.md) |
| `dtls_transport.h` | `xDtlsTransport` | DTLS 1.2 transport with backend-agnostic design (OpenSSL / mbedTLS) | [pc.md](pc.md) |
| `sctp_transport.h` | `xSctpTransport` | SCTP over DTLS via usrsctp for WebRTC DataChannel | [pc.md](pc.md) |
| `ice_agent.h` | `xIceAgent` | Full ICE agent — gathering, checks, nomination, data send/recv | [ice.md](ice.md) |
| `ice_candidate.h` | `xIceCandidate` | Candidate representation and priority calculation (RFC 8445 §5.1.2.1) | — |
| `ice_pair.h` | `xIcePair` | Candidate pair priority and sorting (RFC 8445 §6.1.2.3) | — |
| `sdp.h` | `xIceSdp` | SDP offer/answer encoding and decoding (RFC 4566) | — |
| `stun_msg.h` | `xStunMsg` | STUN message header encoding/decoding (RFC 5389) | — |
| `stun_attr.h` | `xStunAttrWriter` / `xStunAttrIter` | STUN attribute encoding/decoding with integrity and fingerprint | — |
| `stun_txn.h` | `xStunTxnMgr` | STUN transaction manager with exponential-backoff retransmission | — |
| `turn_client.h` | `xTurnClient` | TURN allocation, permissions, channel bindings, and relay data (RFC 5766) | — |
| `turn_channel.h` | `xTurnChannel` | TURN ChannelData framing (RFC 5766 §11) | — |

## Quick Start

### PeerConnection

For a complete C program, run the [two-peer echo example](pc.md#example--loopback-echo). It creates two peers, exchanges their SDP, opens an ordered channel and waits for a round trip with a deadline. The [C++ DataChannel API](../../libxpp/p2p.md) uses the same stack and includes a file sharing example with browser signaling.

### ICE Agent (Low-Level)

This program counts local host candidates and exits. With host candidates alone, `xIceAgentGather` delivers every candidate and the final `NULL` callback before returning. With STUN or TURN configured, drive the event loop until gathering completes.

```c
#include <stdio.h>

#include <x/base/event.h>
#include <x/p2p/ice_agent.h>

static void on_candidate(xIceAgent agent, const char *sdp, void *arg) {
    (void)agent;
    int *count = arg;
    if (sdp) ++*count;
    else printf("Gathered %d host candidates\n", *count);
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    int count = 0;
    xIceConf conf = {0};
    conf.role = xIceRole_Controlling;
    conf.on_candidate = on_candidate;
    conf.ctx = &count;
    xIceAgent agent = xIceAgentCreate(&conf);
    int success = agent && xIceAgentGather(agent) == xErrno_Ok && count > 0;

    xIceAgentDestroy(agent);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return success ? 0 : 1;
}
```

See the [ICE agent API](ice.md) for signaling and [local verification](ice.md#local-verification) for a two-agent exchange.

## Relationship with Other Modules

- **xbase** — Uses [`xEventLoop`](../base/event.md) for I/O multiplexing, [`xSocket`](../base/socket.md) for non-blocking UDP socket management, and timers for ICE connectivity checks and DTLS retransmission.
- **xnet** — Resolves STUN and TURN server addresses with [asynchronous DNS](../net/dns.md).
- **xcrypto** — Provides [HMAC-SHA1, CRC-32 and MD5](../crypto/) for STUN attributes, ICE foundations and TURN credentials.
- **usrsctp** — External dependency. Provides user-space SCTP (RFC 4960) for reliable/unreliable message delivery over the DTLS tunnel.
- **OpenSSL / mbedTLS** — External dependency (DTLS backend, compile-time selection). Provides DTLS 1.2 handshake, encryption, self-signed certificate generation, and SHA-256 fingerprint computation for SDP.
- **Application** — The `xPeerConnection` API exposes a callback-driven interface. Applications create a PeerConnection, exchange SDP offer/answer via a signaling channel, and send/receive messages over DataChannels once connected. For lower-level use, the ICE agent can be used directly.
