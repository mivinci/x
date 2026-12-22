# xhttp TODO

## HTTP/2 Support

### Current Status

The protocol parsing layer (llhttp) is tightly coupled with connection management in `xHttpConn_`:

- `xHttpConn_` directly embeds `llhttp_t` and `llhttp_settings_t`
- llhttp callbacks (`on_url`, `on_header_field`, `on_body`, etc.) directly operate on `xHttpConn_` fields
- Request dispatch (`conn_dispatch_request`) reads method from `conn->parser.method`

### Proposed Approach: Protocol Abstraction + nghttp2

Introduce a protocol handler vtable to isolate HTTP/1.1 and HTTP/2 parsing logic:

```text
┌─────────────────────────────────────────┐
│              xHttpServer                │
│  ┌──────────┐    ┌───────────────────┐  │
│  │ Listener │───▶│   xHttpConn       │  │
│  └──────────┘    │  ┌─────────────┐  │  │
│                  │  │ xHttpProto   │  │  │  <-- protocol handler interface
│                  │  │ (vtable)     │  │  │
│                  │  └──────┬──────┘  │  │
│                  └─────────┼─────────┘  │
│                 ┌──────────┴──────────┐  │
│                 │                     │  │
│          ┌──────┴──────┐   ┌─────────┴──┐
│          │ HTTP/1.1    │   │  HTTP/2     │
│          │ (llhttp)    │   │ (nghttp2)   │
│          └─────────────┘   └────────────┘
└─────────────────────────────────────────┘
```

#### Protocol handler interface

```c
typedef struct xHttpProto_ {
    int  (*on_data)(struct xHttpConn_ *conn, const char *buf, size_t len);
    void (*on_write_ready)(struct xHttpConn_ *conn);
    void (*reset)(struct xHttpConn_ *conn);
    void (*destroy)(struct xHttpConn_ *conn);
    void *state;  // llhttp_t* or nghttp2_session*
} xHttpProto;
```

#### HTTP/2 stream multiplexing

Under HTTP/2, a single connection can have multiple concurrent streams, each representing a request:

```c
struct xHttpStream_ {
    int32_t                      stream_id;
    struct xHttpConn_           *conn;
    xBuffer                      url;
    xBuffer                      headers_raw;
    xBuffer                      body;
    struct xHttpResponseWriter_  writer;
};
```

### Key Differences

| Feature      | HTTP/1.1 (llhttp)       | HTTP/2 (nghttp2)                  |
| ------------ | ----------------------- | --------------------------------- |
| Parsing unit | byte stream → request   | byte stream → frame → stream      |
| Multiplexing | None (pipeline at best) | Native, multiple streams per conn |
| Headers      | Plain text key: value   | HPACK compressed                  |
| Flow control | None                    | Built-in per-stream flow control  |
| SSE          | chunked transfer        | DATA frames on a stream           |

### Status

✅ **Complete** — `xHttpProto` vtable in
`server_private.h`, HTTP/1.1 in `proto_h1.c`,
HTTP/2 in `proto_h2.c` (nghttp2). H1 and H2
coexist on the same port with auto-detection.
Upper-layer APIs (routing, SSE, ResponseWriter)
work transparently with both protocols.

---

## HTTP/3 Support

Implemented in [proto_h3.c](proto_h3.c) with nghttp3 and the standalone
[xquic transport](../../../docs/libx/quic.md). The [paired listener](../../../docs/libx/http/server.md#http3)
runs one router on TCP and UDP. The [client](../../../docs/libx/http/client.md#http-version-configuration)
uses libcurl for preferred and strict HTTP/3 requests.

Revisit a native client when applications need direct control over QUIC
session reuse or flow control. See the [design and deferred work](../../../todos/quic-and-http3.md).
