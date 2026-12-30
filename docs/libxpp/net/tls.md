# TLS

`xpp::net::TlsConfig` owns the configuration strings and `TlsContext` owns a reference to the underlying TLS context. Pass the context to `TcpStream::connect()` to request a TLS handshake. A successful result contains a move-only stream. Its `read()` and `write()` methods use the negotiated transport.

The certificate, key and CA setters accept a native `xpp::Path` or a narrow C string. Each setter copies the path during the call. See [native paths and validation](#native-paths-and-validation) for backend encodings and the default behavior on invalid input.

## Connect from a synchronous caller

This C++11 program takes a `host:port` argument and an optional path to a trusted CA file. Use the hostname on the certificate so the connector can pass it to the TLS backend for name verification and SNI. The narrow CA argument must already use the backend's encoding. The coroutine example below takes a native path, including a wide Windows argument.

```cpp
#include <xpp/event.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    xpp::EventLoop loop;
    if (!loop) return 2;
    xpp::WaitScope scope(loop);
    auto config = xpp::net::TlsConfig::client();
    if (argc > 2) config.with_ca(argv[2]);
    xpp::net::TlsContext tls(config);
    if (!tls) return 3;
    auto outcome = xpp::net::TcpStream::connect(argv[1], tls).into_result().await();
    if (!outcome) return 4;
    auto &connection = *outcome;
    if (!connection) return 5;
    return connection->is_open() ? 0 : 6;
}
```

The outer result reports a runtime failure such as `xpp::AsyncError::Cancelled`. The inner `io::Result<TcpStream>` reports a connection or handshake error. Directly awaiting a rejected promise is fatal by default. [`.into_result()`](../promise/error.md#handle-a-runtime-failure) exposes runtime failures as values in both exception modes.

## Connect from a C++20 coroutine

The `TlsContext` wrapper below goes out of scope after submission. The connector retains the underlying context during resolution and the handshake. The established transport holds its own reference until close.

This program converts the `host:port` argument to a UTF-8 C string and keeps its owner alive through the wait. The CA argument goes directly into a `PathBuf`, preserving native Unix bytes or Windows UTF-16 units.

```cpp
#include <xpp/c_string.h>
#include <xpp/event.h>
#include <xpp/io/error.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/os_string.h>
#include <xpp/path.h>
#include <xpp/promise.h>

xpp::Promise<xpp::io::Result<xpp::net::TcpStream>>
start_connection(const char *address, xpp::Path ca) {
    auto config = xpp::net::TlsConfig::client().with_ca(ca);
    xpp::net::TlsContext tls(config);
    return xpp::net::TcpStream::connect(address, tls);
}

xpp::Promise<bool> connect_and_check(const char *address, xpp::PathBuf ca) {
    auto outcome = co_await start_connection(address, ca.as_path()).into_result();
    if (!outcome) co_return false;
    auto &connection = *outcome;
    co_return connection && connection->is_open();
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    if (argc != 3) return 1;
    xpp::EventLoop loop;
    if (!loop) return 2;
    xpp::WaitScope scope(loop);
    auto host = xpp::OsStr(argv[1]).to_string();
    if (!host) return 4;
    auto address = xpp::CString::from_string(host.unwrap());
    if (!address) return 4;
    return connect_and_check(address->c_str(), xpp::PathBuf(argv[2])).await() ? 0 : 3;
}
```

## API Reference

### TlsConfig

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `client()` | `TlsConfig` | Client defaults (system CA, verify on) |
| `client_insecure()` | `TlsConfig` | Client that skips peer verification |
| `server(cert, key)` | `TlsConfig` | Server config with cert + key paths (`Path` or C string) |
| `server(cert, key, ca)` | `TlsConfig` | Server config with a CA for client verification (`Path` or C string) |
| `with_cert(path)` | `TlsConfig&` | Builder sets the cert path (`Path` or C string) |
| `with_key(path)` | `TlsConfig&` | Builder sets the key path (`Path` or C string) |
| `with_ca(path)` | `TlsConfig&` | Builder sets the CA path (`Path` or C string) |
| `with_key_password(pw)` | `TlsConfig&` | Copy a C string as the key password |
| `with_alpn(protocols)` | `TlsConfig&` | Set the ALPN list from `Vec<CString>` or `Vec<String>` |
| `with_skip_verify(bool)` | `TlsConfig&` | Toggle verification |
| `raw()` | `const xTlsConf*` | Underlying libx config |

Each setter updates a named configuration in place. On a temporary, it returns `TlsConfig&&` so the result can move into a variable. Moving a configuration transfers the owned strings and ALPN pointer table and resets the source.

#### Native paths and validation

Pass `path.as_path()` from a named [`PathBuf`](../path.md) to use the native path overload. On Unix, the setter preserves the original bytes. On Windows, it converts the path to UTF-8 for OpenSSL. The Windows mbedTLS backend uses the process ANSI code page and requires an exact round trip through that encoding. A narrow `const char *` passes bytes up to the first NUL. A null pointer clears a path. An empty `Path` sets an empty name. Check `TlsContext::is_valid()` to detect a failure to load the configured files.

An interior NUL in a native path, a path the backend cannot represent, or an embedded NUL in a `String` ALPN identifier is a fatal configuration error by default. With [xpp exceptions enabled](../promise/error.md#choose-an-exception-mode) (`XPP_ENABLE_EXCEPTIONS=1`), the setter throws `std::invalid_argument` before replacing the previous value. The HTTP `ClientBuilder::tls(Path)` records a conversion failure and reports `http::Error::Kind::Protocol` from `build()`.

#### ALPN identifiers

`with_alpn` copies a named `xpp::Vec<xpp::CString>` or takes ownership of a moved one. A `CString` can hold non-UTF-8 bytes. For UTF-8 names, the setter accepts `xpp::Vec<xpp::String>` and checks the whole list for embedded NULs before replacing the current protocols. An empty list clears ALPN. To handle an embedded NUL as a recoverable error, check the result of `CString::from_bytes(data, len)` or `CString::from_string(text)` before adding an identifier to the list.

```cpp
#include <utility>

#include <xpp/c_string.h>
#include <xpp/net/tls.h>
#include <xpp/vec.h>

int main() {
    xpp::Vec<xpp::CString> protocols;
    protocols.push(xpp::CString("h2"));
    protocols.push(xpp::CString("http/1.1"));
    auto config = xpp::net::TlsConfig::client().with_alpn(std::move(protocols));
    xpp::net::TlsContext tls(config);
    return tls.is_valid() ? 0 : 1;
}
```

### TlsContext

| Method | Returns | Description |
| -------- | --------- | ------------- |
| `TlsContext(conf)` | `TlsContext` | Create context from TlsConfig |
| `TlsContext(const xTlsConf*)` | `TlsContext` | Create from raw libx config |
| `reload(conf)` | `int` | Hot-reload certificates (0 = success) |
| `raw()` | `xTlsCtx` | Underlying libx context |
| `is_valid()` | `bool` | Construction succeeded |
| `operator bool()` | `bool` | Same as `is_valid()` |

## Reloading credentials

Call `context.reload(replacement)` on the `TlsContext` shared with a
listener or connector. It reads and validates the certificate and key
before publishing the replacement. A return value of `-1` leaves the
previous configuration active. On success, transports created after
publication use the new configuration. Established connections and
handshakes already in progress finish with their original configuration.

Supply the verification mode on every reload. Omitting the CA or ALPN
list reuses the corresponding settings. The context keeps its original
client or server role. Reload reads files synchronously, so use
[`xpp::work`](../promise/executor.md#run-blocking-tasks) for blocking file
access and keep both the context and the configuration alive until it finishes.

## Server credentials

libx selects server mode when the configuration contains both a certificate and a private key. For server-side client certificate verification, pass the trusted CA file as the third argument. Supplying both certificate and key through the builder also selects server mode. The example accepts native paths directly. On Windows `wmain` preserves full UTF-16 units. On Unix `main` supplies native bytes.

```cpp
#include <xpp/net/tls.h>
#include <xpp/path.h>

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    if (argc != 4) return 1;
    xpp::PathBuf cert(argv[1]);
    xpp::PathBuf key(argv[2]);
    xpp::PathBuf ca(argv[3]);
    auto config = xpp::net::TlsConfig::server(cert.as_path(), key.as_path(), ca.as_path());
    xpp::net::TlsContext server(config);
    return server.is_valid() ? 0 : 2;
}
```

`TlsConfig::raw()` borrows storage owned by the configuration. Use it while the configuration is alive and stable. `TlsContext::raw()` returns a borrowed libx handle. See [TCP](tcp.md) for stream ownership and the [libx TCP listener](../../libx/net/tcp.md) for server setup.
