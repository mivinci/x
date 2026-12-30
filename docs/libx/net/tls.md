# tls.h — TLS Configuration Types

## Introduction

`tls.h` defines `xTlsConf`, the unified TLS configuration structure shared across libx modules, and `xTlsCtx`, the opaque handle to a shared TLS context. It controls certificate loading, peer verification, and optional ALPN negotiation for both client-side and server-side TLS. These are the central TLS abstractions — the actual TLS handshake is handled by the TLS backend (OpenSSL or mbedTLS) in the transport layer.

## Design Philosophy

1. **Backend-Agnostic** — The config struct contains only file paths and flags. It works identically whether the TLS backend is OpenSSL or mbedTLS.

2. **Zero-Initialize for Defaults** — A zero-initialized `xTlsConf` uses the system CA bundle with full peer and host verification enabled. This is the secure default for both client and server.

3. **Unified Client/Server** — Both roles use `xTlsConf`. Use `xTlsClientCtxCreate` to present a client certificate on outbound connections.

4. **Separation of Concerns** — TLS configuration is defined in xnet (the networking primitives layer) and consumed by xhttp (the HTTP layer). This avoids circular dependencies and allows future modules to reuse the same types.

## API Reference

### xTlsConf

Unified TLS configuration for both client and server.

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `cert` | `const char *` | `NULL` (none) | Path to PEM certificate file |
| `key` | `const char *` | `NULL` (none) | Path to PEM private key file |
| `ca` | `const char *` | `NULL` (system CA) | Path to CA certificate file |
| `key_password` | `const char *` | `NULL` (none) | Password for the PEM private key |
| `alpn` | `const char **` | `NULL` (none) | NULL-terminated ALPN protocol list for either role |
| `skip_verify` | `int` | `0` (verify) | Non-zero to skip peer & host verification |

**Backward-compatible aliases:** `xTlsClientConf` and `xTlsServerConf` are `typedef`'d to `xTlsConf`.

### xTlsCtx

Opaque, reference-counted handle to a shared TLS context. Use `xTlsCtxCreate()` to load a configuration, `xTlsCtxReload()` to update certificates and `xTlsCtxDestroy()` to release the caller's reference.

### xTlsCtxCreate

```c
xTlsCtx xTlsCtxCreate(const xTlsConf *conf);
```

Create a shared TLS context. Loads the certificate (if provided), private key (if provided), optional CA, and optional ALPN list. The returned context can be shared across all connections that use the same TLS configuration.

- `conf` — Pass a valid configuration. Supplying both `cert` and `key` selects server mode. With peer verification enabled, a server requires a trusted client certificate. Set `ca` to the client CA. In client mode, `ca` selects a trust store for the server certificate.
- Returns a TLS context handle, or `NULL` on failure.

### xTlsClientCtxCreate

```c
xTlsCtx xTlsClientCtxCreate(const xTlsConf *conf);
```

Use this constructor for outbound TLS, including mutual TLS with a client certificate and key. The client verifies the server against `ca` or the default trust store. Set `alpn` to the supported application protocols. Pass the resulting context to the TCP connector, or use `xTcpConnStartTls(conn, ctx, hostname)` after establishing a plaintext tunnel. In the latter case, drive the transport handshake to completion before sending application data.

### xTlsCtxDestroy

```c
void xTlsCtxDestroy(xTlsCtx ctx);
```

Release one reference. Passing `NULL` is safe. The final release frees the context.

- TCP connectors and listeners retain a supplied `tls_ctx` during submission. Keep your own reference for future reloads or release it after `xTcpConnect()`, `xTcpConnectManaged()` or `xTcpListenerCreate()` returns. Each transport retains the configuration selected at initialization. See the [shared context example](tcp.md#tls-client-shared-context).
- The WebSocket connector borrows `xWsConnectConf.tls_ctx` while it establishes a connection. Keep the supplied context alive through the connection callback.

### xTlsCtxReload

```c
int xTlsCtxReload(xTlsCtx ctx, const xTlsConf *conf);
```

The call reads and validates the replacement before publishing it atomically.
New transports use the replacement. Existing transports, including pending
handshakes, keep their original configuration until close. A mismatched
certificate and key fail validation on both TLS backends.

- `ctx` — TLS context to reload (must not be NULL).
- `conf` — Supply `cert`, `key` and the desired `skip_verify` value. A null `ca` or `alpn` inherits the corresponding setting. The context keeps its client or server role.
- Returns `0` on success, `-1` on failure (context unchanged).

#### Example: Certificate hot-reload

```c
// Initial setup
xTlsConf tls = {
    .cert = "server.pem",
    .key  = "server-key.pem",
    .alpn = (const char *[]){"h2", "http/1.1", NULL},
};
xTlsCtx ctx = xTlsCtxCreate(&tls);

// ... later, when certificates are renewed ...
xTlsConf new_tls = {
    .cert = "server-new.pem",
    .key  = "server-key-new.pem",
    .alpn = (const char *[]){"h2", "http/1.1", NULL},
};
if (xTlsCtxReload(ctx, &new_tls) == 0) {
    // New connections will use the updated certificates
}
```

### One-Way TLS (Client Verifies Server)

```c
#include <x/net/tls.h>
#include <x/http/client.h>

// Use system CA bundle (zero-init)
xTlsConf tls = {0};
xHttpClientConf conf = {.tls = &tls};
xHttpClient client = xHttpClientCreate(&conf);

// Or specify a CA file
xTlsConf tls_ca = {0};
tls_ca.ca = "ca.pem";
xHttpClientConf conf_ca = {.tls = &tls_ca};
xHttpClient client2 = xHttpClientCreate(&conf_ca);
```

### Skip Verification (Development Only)

```c
xTlsConf tls = {0};
tls.skip_verify = 1;  // DANGER: disables all checks
xHttpClientConf conf = {.tls = &tls};
xHttpClient client = xHttpClientCreate(&conf);
```

### Mutual TLS (mTLS)

```c
// Server: require client certificate (default: verify enabled)
xTlsConf server_tls = {
    .cert = "server.pem",
    .key  = "server-key.pem",
    .ca   = "ca.pem",
};
xHttpServerListenTls(server, "0.0.0.0", 8443, &server_tls);

// Client: present certificate
xTlsConf client_tls = {0};
client_tls.ca   = "ca.pem";
client_tls.cert = "client.pem";
client_tls.key  = "client-key.pem";
xHttpClientConf client_conf = {
    .tls = &client_tls,
};
xHttpClient client = xHttpClientCreate(&client_conf);
```

### Password-Protected Private Key

```c
xTlsConf tls = {0};
tls.ca           = "ca.pem";
tls.cert         = "client.pem";
tls.key          = "client-key-enc.pem";
tls.key_password = "my-secret";
xHttpClientConf conf = {.tls = &tls};
xHttpClient client = xHttpClientCreate(&conf);
```

## Relationship with Other Modules

- **xnet** — `tls.h` declares the context API implemented in `tls_openssl.c` and `tls_mbedtls.c`. The TCP listener accepts `xTcpListenerConf.tls_ctx` and the connector accepts `xTcpConnectConf.tls_ctx`.
- **xhttp** — The HTTP server calls `xTlsCtxCreate()` when `xHttpServerListenTls()` is invoked, setting ALPN to `{"h2", "http/1.1"}`. The HTTP client caches a client context per ALPN policy and verifies the origin hostname even through a proxy tunnel. QUIC handles TLS for HTTP/3. The WebSocket client supports both `xTlsConf` and a shared `xTlsCtx` via `xWsConnectConf.tls_ctx`. See the [TLS Deployment Guide](../http/tls.md) for end-to-end examples.

## Security Notes

- **Never use `skip_verify = 1` in production.** It disables all certificate validation.
- **Keep private keys secure.** Use restrictive file permissions (`chmod 600`).
- **For mTLS, set `ca` to the signing CA on the server side.** Zero-initialized `skip_verify` means verification is enabled by default.
- **The config struct does not copy strings.** The caller must ensure that file path strings remain valid until `xHttpClientCreate()` or `xHttpServerListenTls()` returns (the library deep-copies them internally).
