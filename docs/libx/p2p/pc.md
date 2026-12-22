# PeerConnection — `peer_connection.h`

## Overview

`xPeerConnection` is the top-level WebRTC API in the xp2p module. It orchestrates the full protocol stack — **ICE** (connectivity) → **DTLS** (encryption) → **SCTP** (transport) → **DataChannel** (messaging) — into a single, easy-to-use handle that mirrors the browser `RTCPeerConnection` API.

The PeerConnection manages:

- **SDP Negotiation** — Create offer/answer, set local/remote descriptions, and add trickle ICE candidates.
- **ICE Connectivity** — Gathers candidates, performs connectivity checks, and selects the best path.
- **DTLS Encryption** — Performs a DTLS 1.2 handshake over the ICE transport with self-signed ECDSA P-256 certificates.
- **SCTP Association** — Establishes a user-space SCTP association (via usrsctp) over the encrypted DTLS channel.
- **DataChannel** — Implements the DataChannel Establishment Protocol (DCEP, RFC 8832) for creating reliable/unreliable message channels.

## Header

```c
#include <x/p2p/peer_connection.h>
```

## Architecture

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

## Protocol Stack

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

## Connection States

```text
New → Connecting → Connected → Closed
                ↘            ↗
              Failed / Disconnected
```

| State | Value | Description |
| --- | --- | --- |
| `xPeerConnectionState_New` | 0 | Initial state, no activity yet. |
| `xPeerConnectionState_Connecting` | 1 | ICE/DTLS/SCTP handshake in progress. |
| `xPeerConnectionState_Connected` | 2 | DataChannel ready for use. |
| `xPeerConnectionState_Disconnected` | 3 | An established connection lost connectivity. Start a new peer for a fresh negotiation. |
| `xPeerConnectionState_Failed` | 4 | Unrecoverable failure. |
| `xPeerConnectionState_Closed` | 5 | Explicitly closed by the application. |

## Configuration

```c
struct xPeerConnectionConf {
    /* ICE configuration */
    const char *stun_server;     /* STUN server "host:port" or NULL.       */
    const char *turn_server;     /* TURN server "host:port" or NULL.       */
    const char *turn_username;   /* TURN credential username.              */
    const char *turn_password;   /* TURN credential password.              */
    bool        enable_ipv6;     /* Enable IPv6 candidates (default: false). */

    /* SCTP port (0 = default 5000). */
    uint16_t sctp_port;

    /* Callbacks */
    xPeerConnectionOnStateChange  on_state_change;
    xPeerConnectionOnIceCandidate on_ice_candidate;
    xPeerConnectionOnDataChannel  on_datachannel;

    /* Defaults for remote channels and local channels without callbacks. */
    xDataChannelOnOpen    on_dc_open;
    xDataChannelOnMessage on_dc_message;
    xDataChannelOnClose   on_dc_close;
    void                 *ctx;   /* Forwarded to all callbacks. */
};
```

## Callbacks

### xPeerConnectionOnStateChange

```c
typedef void (*xPeerConnectionOnStateChange)(xPeerConnection pc,
                                             xPeerConnectionState state,
                                             void *arg);
```

Called when the overall connection state changes. Use this to detect when the full stack (ICE + DTLS + SCTP) is ready or has failed.

### xPeerConnectionOnIceCandidate

```c
typedef void (*xPeerConnectionOnIceCandidate)(xPeerConnection pc,
                                              const char *candidate_sdp,
                                              void *arg);
```

Gathering can call this function synchronously during description creation. Copy the temporary `a=candidate:…\r\n` line before returning. Forward new candidates after the description and omit the `a=` prefix and line ending for a browser's `RTCIceCandidate.candidate` field. A `NULL` line signals the end of gathering.

### xPeerConnectionOnDataChannel

```c
typedef void (*xPeerConnectionOnDataChannel)(xPeerConnection pc,
                                             xDataChannel channel,
                                             void *arg);
```

Called when the remote peer opens a DataChannel. The handle is open. Use `xDataChannelSetCallbacks` here to select a context and callbacks for this channel before its `on_open` runs.

## API Reference

### Lifecycle

| Function | Description |
| --- | --- |
| `xPeerConnectionCreate(conf)` | Create a peer and its ICE agent on the current loop. Server strings are copied. Keep the callback context alive through destruction. Returns `NULL` on failure. |
| `xPeerConnectionDestroy(pc)` | Destroy the PeerConnection and all owned resources (DataChannel, SCTP, DTLS, ICE). Safe to call with `NULL`. |

### SDP Negotiation

| Function | Description |
| --- | --- |
| `xPeerConnectionCreateOffer(pc)` | Start gathering and create an offer with `setup:actpass` and available ICE candidates. Free the returned string with `free()`. |
| `xPeerConnectionCreateAnswer(pc)` | After applying the offer, start gathering and create an answer with the negotiated role and media ID. Free the string with `free()`. |
| `xPeerConnectionSetLocalDescription(pc, sdp)` | Compatibility call that starts gathering if needed. Creating an offer or answer already starts it. |
| `xPeerConnectionSetRemoteDescription(pc, sdp)` | Apply one remote description, including ICE credentials, DTLS role and SHA-256 fingerprint, SCTP port, message limit and remote candidates. A second successful negotiation requires a new peer. |
| `xPeerConnectionAddIceCandidate(pc, sdp)` | Add a single remote ICE candidate (Trickle ICE). |

### DataChannel

| Function | Description |
| --- | --- |
| `xPeerConnectionCreateDataChannel(pc, conf)` | With SCTP connected, returns a connecting channel or `NULL` on failure. Before connection it queues the configuration and returns `NULL`. Obtain the handle in `on_open`. |

### Accessors

| Function | Description |
| --- | --- |
| `xPeerConnectionGetState(pc)` | Get the current connection state. |
| `xPeerConnectionGetMaxMessageSize(pc)` | Get the outgoing limit in bytes. A missing or zero remote limit uses the local ceiling of 65,536 bytes. |
| `xPeerConnectionGetIceAgent(pc)` | Get the underlying ICE agent handle. |
| `xPeerConnectionGetDtlsTransport(pc)` | Get the DTLS transport handle. |
| `xPeerConnectionGetSctpTransport(pc)` | Get the SCTP transport handle. |
| `xPeerConnectionGetDataChannelMgr(pc)` | Get the DataChannel manager handle. |

## DataChannel API

Once a DataChannel is obtained (via `xPeerConnectionCreateDataChannel` or the `on_datachannel` callback), use the following APIs:

### DataChannel Configuration

```c
struct xDataChannelConf {
    char     label[256];          /* Channel label.                       */
    char     protocol[256];       /* Sub-protocol (optional).             */
    bool     ordered;             /* Set true for ordered delivery.       */
    uint16_t max_retransmits;     /* Max retransmits (0 = reliable).      */
    uint16_t max_packet_life_time; /* Max lifetime ms (0 = reliable).     */

    /* Per-channel callbacks and context form one set. */
    xDataChannelOnOpen    on_open;
    xDataChannelOnMessage on_message;
    xDataChannelOnClose   on_close;
    xDataChannelOnError   on_error;
    xDataChannelOnBufferedAmountLow on_buffered_amount_low;
    void                 *ctx;
};
```

### DataChannel Functions

| Function | Description |
| --- | --- |
| `xDataChannelSendString(channel, str, len)` | Send a UTF-8 string message. |
| `xDataChannelSendBinary(channel, data, len)` | Send a binary message. |
| `xDataChannelClose(channel)` | Stop sending and request a stream reset. In-flight incoming messages can still reach `on_message`. |
| `xDataChannelSetCallbacks(channel, conf)` | Replace the callbacks and context together. Passing `NULL` clears them. |
| `xDataChannelGetBufferedAmount(channel)` | Payload bytes accepted since the last SCTP drain notification. |
| `xDataChannelSetBufferedAmountLowThreshold(channel, n)` | Set the per-channel low-water mark in bytes. |
| `xDataChannelGetLabel(channel)` | Get the channel label. |
| `xDataChannelGetState(channel)` | Get the current channel state (`Connecting`, `Open`, `Closing`, `Closed`). |
| `xDataChannelGetStreamId(channel)` | Get the underlying SCTP stream ID. |

The association allows 64 simultaneous channels. The DTLS client opens even stream IDs and the server opens odd ones. Use NUL-terminated labels and protocols of at most 255 bytes each. Set at most one partial reliability bound. A send accepts a complete message or returns an error. Retry `xErrno_Again` after `on_buffered_amount_low`. Zero-length text and binary messages are distinct from stream closure.

The manager owns channel handles. A channel remains valid through `on_close` and is released as the callback returns. If the stream reset cannot be submitted, closing may complete synchronously. Clear callbacks before releasing their context early.

### DataChannel States

| State | Value | Description |
| --- | --- | --- |
| `xDataChannelState_Connecting` | 0 | OPEN sent, waiting for ACK. |
| `xDataChannelState_Open` | 1 | Channel is open for data. |
| `xDataChannelState_Closing` | 2 | Close initiated. |
| `xDataChannelState_Closed` | 3 | Channel is closed. |

## Connection Lifecycle Flow

```mermaid
sequenceDiagram
    participant App as Application
    participant A as Offerer
    participant B as Answerer

    App->>A: xPeerConnectionCreateOffer()
    A-->>App: SDP with current candidates
    App->>B: xPeerConnectionSetRemoteDescription(offer)
    App->>B: xPeerConnectionCreateAnswer()
    B-->>App: SDP with current candidates
    App->>A: xPeerConnectionSetRemoteDescription(answer)
    Note over A,B: Forward later candidates through signaling
    A->>B: ICE connectivity checks
    B->>A: DTLS handshake
    Note over A,B: Verify both SDP fingerprints
    A->>B: SCTP association
    A-->>App: Connected
    B-->>App: Connected
    App->>A: xPeerConnectionCreateDataChannel()
    A->>B: DCEP OPEN
    B-->>A: DCEP ACK
    B-->>App: on_datachannel(channel)
    A-->>App: on_dc_open(channel)
    App->>A: xDataChannelSendString()
    A->>B: SCTP user message
    B-->>App: on_dc_message()
```

## Example — Loopback Echo

These peers share a loop and exchange their host candidates in memory. The offerer queues its channel before connecting. The answerer echoes one text message. The program returns success only after receiving the echo.

```c
#include <stdlib.h>
#include <string.h>

#include <x/base/event.h>
#include <x/p2p/peer_connection.h>

static void send_ping(xDataChannel channel, void *arg) {
    (void)arg;
    xDataChannelSendString(channel, "ping", 4);
}

static void echo(xDataChannel channel, xDataChannelMsgType type,
                 const uint8_t *data, size_t len, void *arg) {
    (void)arg;
    if (type == xDataChannelMsgType_String)
        xDataChannelSendString(channel, (const char *)data, len);
}

static void receive(xDataChannel channel, xDataChannelMsgType type,
                    const uint8_t *data, size_t len, void *arg) {
    (void)channel;
    bool *received = arg;
    *received = type == xDataChannelMsgType_String && len == 4 && !memcmp(data, "ping", 4);
}

static void expire(void *arg) {
    *(bool *)arg = true;
}

int main(void) {
    xEventLoop loop = xEventLoopCreate();
    if (!loop) return 1;
    xEventLoopEnter(loop);

    bool received = false, expired = false;
    xPeerConnectionConf left = {0}, right = {0};
    left.on_dc_open = send_ping;
    left.on_dc_message = receive;
    left.ctx = &received;
    right.on_dc_message = echo;
    xPeerConnection a = xPeerConnectionCreate(&left);
    xPeerConnection b = xPeerConnectionCreate(&right);
    char *offer = NULL, *answer = NULL;
    if (!a || !b) goto cleanup;

    xDataChannelConf channel = {0};
    strcpy(channel.label, "echo");
    channel.ordered = true;
    xPeerConnectionCreateDataChannel(a, &channel);

    offer = xPeerConnectionCreateOffer(a);
    if (!offer || xPeerConnectionSetRemoteDescription(b, offer) != xErrno_Ok) goto cleanup;
    answer = xPeerConnectionCreateAnswer(b);
    if (!answer || xPeerConnectionSetRemoteDescription(a, answer) != xErrno_Ok) goto cleanup;

    xTimer deadline = xTimerStart(expire, &expired, NULL, 10000, 0);
    if (!deadline) goto cleanup;
    while (!received && !expired) xEventLoopRun(loop, X_RUN_ONCE);
    if (!expired) xTimerStop(deadline);

cleanup:
    free(offer);
    free(answer);
    xPeerConnectionDestroy(a);
    xPeerConnectionDestroy(b);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
    return received ? 0 : 1;
}
```

Link this program with the `xp2p` CMake target. For a browser and WebSocket signaling, see [the C++ file sharing example](../../libxpp/p2p.md#share-files-with-a-browser).

## DTLS Backend

The DTLS layer supports two TLS backends, selected at compile time:

| Backend | CMake Option | Description |
| --- | --- | --- |
| OpenSSL | `-DX_TLS_BACKEND=openssl` (default) | Uses OpenSSL for DTLS 1.2 handshake and encryption. |
| mbedTLS | `-DX_TLS_BACKEND=mbedtls` | Uses mbedTLS for DTLS 1.2 handshake and encryption. |

The first local description generates a self-signed certificate. The same certificate supplies the SDP SHA-256 fingerprint and the DTLS handshake. The transport verifies the certificate received during the handshake against the remote description. A mismatch fails the connection before SCTP starts. Authenticate the signaling exchange to protect the fingerprints.

## Thread Safety

| Operation | Thread Safety |
| --- | --- |
| `xPeerConnectionCreate()` | Call from event loop thread only |
| `xPeerConnectionDestroy()` | Call from event loop thread only |
| `xPeerConnectionCreateOffer/Answer()` | Call from event loop thread only |
| `xPeerConnectionSetLocal/RemoteDescription()` | Call from event loop thread only |
| `xDataChannelSendString/Binary()` | Call from event loop thread only |
| All callbacks | Always invoked on event loop thread |

## Error Handling

| Scenario | Behavior |
| --- | --- |
| `NULL` loop or conf in `Create` | Returns `NULL` |
| ICE gathering failure | `on_state_change` reports `Failed` |
| DTLS handshake failure | `on_state_change` reports `Failed` |
| SCTP association failure | `on_state_change` reports `Failed` |
| Invalid remote SDP | `SetRemoteDescription` returns error `xErrno` |
| Send while the channel is closing | Returns `xErrno` error |
| `xPeerConnectionDestroy(NULL)` | No-op (safe) |

## Lifetime and signaling

Use the peer on the loop that created it. Set the peer callbacks before creation. Local channels that specify any callback use their own callback set and context. Each channel can then replace its callbacks with `xDataChannelSetCallbacks`. Copy message bytes inside the callback if they need to outlive it.

For trickle ICE, send the description first and forward new candidates as they arrive. For relay-only gathering, call `xIceAgentSetRelayOnly(xPeerConnectionGetIceAgent(pc), true)` before creating the local description. See [ICE gathering](ice.md#gathering) for TURN settings.

The peer owns the handles returned by its ICE, DTLS, SCTP and channel-manager accessors. Call `xPeerConnectionDestroy` once on the owning loop after returning from callbacks.

## Comparison with Other Libraries

| Feature | xp2p PeerConnection | libdatachannel | Pion (Go) | libwebrtc (Google) | webtransport-go |
| --- | --- | --- | --- | --- | --- |
| **Language** | C99 | C++ | Go | C++ | Go |
| **I/O Model** | Async (xEventLoop, single-threaded) | Async (internal thread pool) | Goroutines | Multi-threaded | Goroutines |
| **ICE** | Built-in (RFC 8445, full agent) | Built-in (libnice / libjuice) | Built-in | Built-in | N/A (QUIC) |
| **DTLS Backend** | Pluggable (OpenSSL / mbedTLS) | GnuTLS / OpenSSL | pion/dtls (pure Go) | BoringSSL | N/A (QUIC TLS) |
| **SCTP** | usrsctp (user-space) | usrsctp | pion/sctp (pure Go) | usrsctp | N/A |
| **DataChannel** | DCEP (RFC 8832) | DCEP (RFC 8832) | DCEP (RFC 8832) | DCEP (RFC 8832) | Datagrams / Streams |
| **Audio/Video** | Not supported (data-only) | Optional (via libSRTP) | Full media stack | Full media stack | Not applicable |
| **Binary Size** | ~200 KiB (shared lib) | ~1 MiB | ~10 MiB (static) | ~50 MiB | ~5 MiB |
| **Dependencies** | xbase, xnet, xcrypto, usrsctp, OpenSSL or mbedTLS | usrsctp, GnuTLS/OpenSSL | Pure Go (zero CGo) | Many (build system) | Pure Go |
| **Thread Model** | Single event loop thread | Internal thread pool | Per-connection goroutines | Complex multi-threaded | Per-connection goroutines |
| **API Style** | C function pointers (callbacks) | C++ lambdas / callbacks | Go interfaces / channels | C++ observers | Go interfaces |

The SCTP transport queues packets and notifications from usrsctp for the owning event loop. A pending delivery identifies its transport by a unique token, so the loop can discard it if the peer has already been destroyed.

## Relationship with Other Modules

- **xbase** — Uses [`xEventLoop`](../base/event.md) for I/O multiplexing, [`xSocket`](../base/socket.md) for non-blocking UDP socket management, and timers for ICE connectivity checks and DTLS retransmission.
- **xnet** — Resolves STUN and TURN server names through [asynchronous DNS](../net/dns.md).
- **xcrypto** — Supplies [HMAC-SHA1, CRC-32 and MD5](../crypto/) for ICE, STUN and TURN.
- **usrsctp** — External dependency. Provides user-space SCTP (RFC 4960) for reliable/unreliable message delivery over the DTLS tunnel. Runs its own timer thread for retransmission.
- **OpenSSL / mbedTLS** — External dependency (DTLS backend, compile-time selection via `X_TLS_BACKEND`). Provides DTLS 1.2 handshake, encryption, self-signed certificate generation, and SHA-256 fingerprint computation for SDP.
