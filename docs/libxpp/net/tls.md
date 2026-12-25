# TLS

`xpp::net::TlsConfig` owns the configuration strings and `TlsContext` owns a reference to the underlying TLS context. Pass the context to `TcpStream::connect()` to request a TLS handshake. A successful result contains a move-only stream. Its `read()` and `write()` methods use the negotiated transport. The certificate, key and CA setters accept `xpp::Path` or a C string. The setter converts and copies a native path for the linked TLS backend. The borrowed path need not outlive that call.

## Connect from a synchronous caller

This C++11 program takes a `host:port` argument and an optional path to a trusted CA file. Use the hostname on the certificate so the connector can pass it to the TLS backend for name verification and SNI. `TcpStream::connect` takes a narrow C string. The example therefore keeps `main`. The CA argument is validated as UTF-8 by `xpp::String::from_utf8` and then converted with `xpp::PathBuf::from_string`. On Windows this accepts only CA paths supplied as UTF-8 bytes. For arbitrary Unicode paths, convert a wide `wmain` argument to UTF-8 or use a narrow encoded path before this conversion.

```cpp
#include <utility>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/path.h>
#include <xpp/string.h>

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    xpp::EventLoop loop;
    if (!loop) return 2;
    xpp::WaitScope scope(loop);
    auto config = xpp::net::TlsConfig::client();
    if (argc > 2) {
        auto text = xpp::String::from_utf8(argv[2]);
        if (!text) return 6;
        xpp::PathBuf ca = xpp::PathBuf::from_string(text.unwrap());
        config.with_ca(ca.as_path());
    }
    xpp::net::TlsContext tls(config);
    if (!tls) return 3;
    auto result = xpp::net::TcpStream::connect(argv[1], tls).await();
    if (result.is_err()) return 4;
    auto stream = std::move(result).unwrap();
    return stream.is_open() ? 0 : 5;
}
```

## Connect from a C++20 coroutine

`co_await` yields `io::Result<TcpStream>`. Check the result before moving out the stream. The C++ wrapper below goes out of scope after submission. The connector retains the underlying context during resolution and the handshake. The established transport holds its own reference until close.

This program also keeps `main` because `TcpStream::connect` takes a narrow `host:port` C string. It validates the CA argument as UTF-8 before converting it to a `PathBuf`, with the same Windows input rules as the synchronous example.

```cpp
#include <utility>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/path.h>
#include <xpp/string.h>

xpp::Promise<xpp::io::Result<xpp::net::TcpStream>>
start_connection(const char *address, xpp::PathBuf ca) {
    auto config = xpp::net::TlsConfig::client().with_ca(ca.as_path());
    xpp::net::TlsContext tls(config);
    return xpp::net::TcpStream::connect(address, tls);
}

// start_connection() copies the path before returning the pending connection.
xpp::Promise<bool> connect_and_check(const char *address, xpp::PathBuf ca) {
    auto result = co_await start_connection(address, std::move(ca));
    if (result.is_err()) co_return false;
    auto stream = std::move(result).unwrap();
    co_return stream.is_open();
}

int main(int argc, char **argv) {
    if (argc != 3) return 1;
    xpp::EventLoop loop;
    if (!loop) return 2;
    xpp::WaitScope scope(loop);
    auto text = xpp::String::from_utf8(argv[2]);
    if (!text) return 4;
    xpp::PathBuf ca = xpp::PathBuf::from_string(text.unwrap());
    return connect_and_check(argv[1], std::move(ca)).await() ? 0 : 3;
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
| `with_key_password(pw)` | `TlsConfig&` | Builder: set key password |
| `with_alpn(protocols)` | `TlsConfig&` | Builder: set ALPN list |
| `with_skip_verify(bool)` | `TlsConfig&` | Builder: toggle verification |
| `raw()` | `const xTlsConf*` | Underlying libx config |

Each builder updates a named configuration in place. On a temporary, it returns `TlsConfig&&` so the result can move into a variable. `with_alpn` copies its list of protocols from `xpp::Vec<xpp::String>` or `xpp::Vec<std::string>`. The configuration owns the copies and the C pointer table. Moves transfer the storage and reset the source. A null `const char *` clears a path. An empty `Path` is stored as an empty path and later fails context construction. A `Path` setter throws `std::invalid_argument` when `Path::to_c_string()` fails. This can happen with an interior NUL or an unrepresentable Windows path. `ClientBuilder::tls` records that failure for `build()`.

On Windows, OpenSSL consumes UTF-8 path strings. The Windows mbedTLS backend uses the process ANSI code page, so it accepts only paths that round-trip strictly through that code page. Other paths throw `std::invalid_argument` from `TlsConfig` and produce an `http::Error::Kind::Protocol` error from `ClientBuilder::build()`.

```cpp
#include <xpp/net/tls.h>
#include <xpp/string.h>
#include <xpp/vec.h>

int main() {
    xpp::Vec<xpp::String> protocols;
    protocols.push(xpp::String::from_utf8("h2").unwrap());
    protocols.push(xpp::String::from_utf8("http/1.1").unwrap());
    auto config = xpp::net::TlsConfig::client().with_alpn(protocols);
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
