# XPP SDK and components

Each release ships one `xpp-<version>.tar.gz`. C and C++ programs share the SDK
root and its headers. Native libraries are grouped by target platform and linkage.
An SDK with both ARM64 builds has this layout.

```text
xpp-<version>/
├── include/
│   ├── x/                       C99 headers
│   ├── xpp/                     C++ headers, including core.h and serde/
│   └── xpp_check/               Checker annotations
├── lib/
│   ├── cmake/x/                 Component definitions and library locations
│   ├── linux-aarch64/
│   │   ├── static/              libxbase.a, ...
│   │   └── shared/              libxbase.so, ...
│   └── macos-arm64/
│       ├── static/              libxbase.a, ...
│       └── shared/              libxbase.dylib, ...
├── bin/<platform>/xpp-check
├── libexec/xpp/
│   ├── protoc-gen-xpp/
│   └── flight-recorder/
└── share/licenses/
```

## Use an installed package

Set `sdk` to the absolute path of the extracted directory containing `include/`
and `lib/`. Pass that path to CMake through `CMAKE_PREFIX_PATH`.
The following project uses C++11 and the standalone Core headers.

```cmake
cmake_minimum_required(VERSION 3.16)
project(example LANGUAGES CXX)

find_package(x CONFIG REQUIRED COMPONENTS core)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE xpp::core)
```

```cpp
#include <xpp/core.h>

int main() {
  xpp::Vec<int> values;
  values.push(42);
  XPP_IF_SOME(value, values.pop()) {
    return *value == 42 ? 0 : 1;
  }
  return 2;
}
```

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="$sdk" -DCMAKE_CXX_STANDARD=11
cmake --build build
./build/app
```

Core and Serde also work directly with `-I"$sdk/include"` on a C++11 compiler.
Include `<xpp/vec.h>` or a [map or set header](libxpp/maps.md) such as
`<xpp/hash_map.h>` for a single type or `<xpp/core.h>` for all foundation
types. Include `<xpp/serde/bin.h>`, `<xpp/serde/macros.h>` or
`<xpp/serde/protobuf.h>` directly for [serialization](libxpp/serde/README.md).

For an HTTP service using PostgreSQL, request two components from the SDK.

```cmake
find_package(x CONFIG REQUIRED COMPONENTS http pg)
add_executable(server server.cpp)
target_link_libraries(server PRIVATE xpp::http xpp::pg)
```

A C consumer can use a C-only toolchain.

```cmake
cmake_minimum_required(VERSION 3.16)
project(client LANGUAGES C)
find_package(x CONFIG REQUIRED COMPONENTS net)
add_executable(client client.c)
target_link_libraries(client PRIVATE x::net)
```

`find_package(x CONFIG REQUIRED COMPONENTS runtime OPTIONAL_COMPONENTS sqlite)`
sets `x_sqlite_FOUND` when SQLite is available. Subsequent calls can add components.
In a full SDK, `find_package(x CONFIG REQUIRED)` loads the aggregate targets
`x::all` and `xpp::all`. Link each database driver explicitly.

CMake selects native libraries for the target operating system and architecture.
When both variants are present, it defaults to shared libraries. To require static
libraries, set `X_BUILD_STATIC` before the first native component lookup.

```cmake
set(X_BUILD_STATIC ON)
find_package(x CONFIG REQUIRED COMPONENTS runtime)
target_link_libraries(app PRIVATE xpp::runtime)
```

Set `X_BUILD_STATIC` to `OFF` to require shared libraries. Leaving it unset also
supports an SDK containing a single linkage. Multiple lookups in one directory
use the same linkage. Core and Serde work on any platform with a C++11 compiler.

## Select components

Set `X_COMPONENTS` before adding the source tree to an existing project.

```cmake
set(X_COMPONENTS http pg)
add_subdirectory(third_party/x)
target_link_libraries(server PRIVATE xpp::http xpp::pg)
```

The source tree also provides the original `x`, `xpp` and individual target names
such as `xbase`. The same component list controls configuration, installation and
archive contents. A runtime-only build needs a C and C++ compiler and the platform
SDK. On a clean build directory, tests default off for explicit component selections
and subprojects.

```bash
cmake -S . -B build-runtime -DX_COMPONENTS=runtime -DCMAKE_BUILD_TYPE=Release
cmake --build build-runtime
cmake --install build-runtime --prefix "$PWD/runtime-sdk"
```

| Component | C++ target | What it adds |
| --- | --- | --- |
| `core` | `xpp::core` | Value types, containers, ownership, strings and paths |
| `serde` | `xpp::serde` | Core, binary serialization and Protobuf |
| `runtime` | `xpp::runtime` | Core, `xbase`, tasks, promises, timers, synchronization, processes and streams |
| `fs` | `xpp::fs` | Runtime and asynchronous files |
| `net` | `xpp::net` | Runtime, sockets, DNS lookups, TLS and framed I/O |
| `json` | `xpp::json` | Serde and the native JSON backend |
| `http` | `xpp::http` | Networking, HTTP/1.1 and HTTP/2, WebSockets and SSE |
| `grpc` | `xpp::grpc` | HTTP and Protobuf |
| `ice;net` | `xpp::ice` | [Native ICE datagrams](libx/rtc.md#independent-ice), STUN and TURN |
| `rtc;net` | `xpp::rtc` | [WebRTC DataChannels](libxpp/rtc.md), DTLS and in-tree SCTP |
| `bt;fs;http` | `xpp::bt` | [BitTorrent downloads](libxpp/bt.md), TCP peers, trackers, disk storage and range reads |
| `bt;fs;http;utp` | `xpp::utp` | Optional uTP adapter for BitTorrent |
| `quic` | `xpp::quic` | Standalone QUIC using ngtcp2 and OpenSSL |
| `http3` | `xpp::http3` | HTTP, QUIC and nghttp3 |
| `webtransport` | `xpp::webtransport` | WebTransport sessions on HTTP/3 |
| `sql` | `xpp::sql` | Runtime and the shared SQL interface |
| `pg`, `sqlite`, `mysql` | `xpp::pg`, `xpp::sqlite`, `xpp::mysql` | SQL and the requested [database driver](libxpp/sql.md) |
| `tracing` | `xpp::tracing` | Runtime, logging, tracing and Flight Recorder |
| `otlp` | `xpp::otlp` | Tracing with HTTP and Protobuf export |

Native components use the `x::` prefix with `base`, `buf`, `log`, `trace`, `fs`,
`dns`, `net`, `crypto`, `ice`, `rtc`, `json`, `quic`, `http`, `bt`, `utp`, `pg`, `sqlite` and `mysql`.
Select `bt` or `utp` individually for the [C99 protocol cores](libx/bt.md).
For WebTorrent, add `rtc` and `json` to the BitTorrent driver and link `xpp::rtc` and `xpp::json`.
Select `ice` or `rtc` alone for the C protocol core. Select `net` as well when
building and finding the C++ drivers, for example `find_package(x CONFIG REQUIRED COMPONENTS rtc net)`.
The standalone DNS protocol API is in `x::dns`. HTTP/3 and WebTransport extend
`x::http`.

An empty `X_COMPONENTS` uses the default build and the existing optional feature
switches. An explicit list selects the SQL drivers, QUIC, HTTP/3 and WebTransport
by name, including prerequisites. Selecting `tracing`, `trace` or `otlp` enables
native recording. `X_TRACING=ON` also adds native tracing to a runtime build.

Set `X_TLS_BACKEND` to `auto`, `openssl`, `mbedtls` or `none`. The default build
includes ICE and WebRTC with both C++ drivers. WebRTC uses OpenSSL or mbedTLS for
DTLS. With `none`, `x::ice` and `xpp::ice` provide native datagrams using built-in hashes.
HTTP/3 needs a TCP TLS backend alongside the [QUIC dependencies](libx/quic.md#build).

Link the CMake targets to inherit the producer's tracing, simulation, fiber and
exception settings. Keep these settings consistent across translation units.
Standalone Core supports `-fno-exceptions -fno-rtti` and writes fatal diagnostics
to standard error. Runtime builds use `xLog`. Both support the
[custom fatal handler](libxpp/panic.md#fatal-error-handler).

## Build the SDK

The `x_package` target writes one file, `packages/xpp-<version>.tar.gz`, in the
build directory. Use `X_PACKAGE_VERSION` to supply the numeric release version.
The development default is `0.0.0`. The archive contains the selected components.
Use relative install directories so the whole tree can move together.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DX_BUILD_TESTS=OFF
cmake --build build --target x_package -j 4
sh scripts/test-packages.sh build/packages/xpp-0.0.0.tar.gz
```

To package just the portable headers and their generator, configure a fresh build
with `-DX_COMPONENTS="core;serde"`. This configuration enables only C++.

### Combine native variants

Each build contributes one target platform and linkage. Install additional
builds into clean, separate prefixes. Pass their absolute paths to the final
build in `X_PACKAGE_PREFIXES`, separated by semicolons. This example produces
one SDK containing both static and shared libraries.

```bash
cmake -S . -B build-static -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DX_BUILD_TESTS=OFF -DCMAKE_INSTALL_LIBDIR=lib -DX_BUILD_STATIC=ON
cmake --build build-static -j 4
cmake --install build-static --prefix "$PWD/stage/static"

cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DX_BUILD_TESTS=OFF -DCMAKE_INSTALL_LIBDIR=lib -DX_BUILD_SHARED=ON \
  -DX_PACKAGE_PREFIXES="$PWD/stage/static"
cmake --build build-release --target x_package -j 4
sh scripts/test-packages.sh build-release/packages/xpp-0.0.0.tar.gz
```

For a second platform, copy its installation prefix to the packaging machine and
append its path to `X_PACKAGE_PREFIXES`. Use the same source revision, version,
CMake version and relative install directories for each build. Packaging checks
that files at shared paths have identical contents before publishing the archive.
Run the verification script on each platform. It moves the SDK to a new path
and uses Ninja to build and run C99 and C++11 consumers for the local variants.

Static libraries resolve external link dependencies when the corresponding
component is requested. HTTP uses system llhttp when available and embeds the
generated parser when built from the source fallback. Shared libraries need
their external runtime libraries at load time.

## Development tools

Select `serde` for the [Protobuf plugin](libxpp/grpc.md) and `tracing` for the
[Flight Recorder report](libxpp/tracing.md#flight-recorder). The plugin requires
Python 3 with the `protobuf` package. The report uses Python 3.9 or newer and the
bundled HTML template.

Set `XPP_BUILD_CHECK=ON` with CMake 3.20 or newer and the LLVM/Clang development
packages to include the checker, annotations and `lib/cmake/x/XppCheck.cmake`.
Use the checker for the host platform with its matching LLVM/Clang runtime.
Generate `compile_commands.json` with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`.

```bash
"$sdk/bin/macos-arm64/xpp-check" --xpp-include="$sdk/include" -p build main.cpp
protoc --plugin=protoc-gen-xpp="$sdk/libexec/xpp/protoc-gen-xpp/protoc-gen-xpp" \
  --xpp_out=. service.proto
"$sdk/libexec/xpp/flight-recorder/report.py" snapshot.json -o report.html
```
