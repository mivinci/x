# Join

## Introduction

`xpp::io::join(reader, writer)` combines a reader and writer into a single type. In C++20 the template parameters are constrained by `AsyncReader` and `AsyncWriter`; C++11 builds use duck typing. It is useful when you have separate read/write halves or need a single handle that exposes both directions.

`Join<R, W>` moves the reader and writer into its own members and is move-only. Its forwarding methods do not add lifetime protection beyond what the wrapped types provide, so keep the `Join` object alive and unmoved until every returned promise completes or is destroyed. Buffers passed to read/write are borrowed for the same period. `flush()` and `close()` are forwarded only to the writer; they require the writer type to provide those methods (the C++20 `AsyncWriter` constraint only checks `write`). Use `.await()` from the top-level stack or an independent `xpp::fiber`. Inside an ordinary `spawn` task, `.then()` callback, or event callback, return or chain the promise. Inside a C++20 coroutine, use `co_await`. A synchronous `.await()` in any of those async contexts throws `xpp::BlockingAwaitError`.

## Example — `.await()`

```cpp
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>

xpp::EventLoop loop;
xpp::WaitScope scope(loop);

auto halves = xpp::io::simplex(256);
auto joined = xpp::io::join(std::move(halves.first), std::move(halves.second));

// Now reads from reader and writes to writer through a single object
joined.write("hello", 5).await();
char buf[8];
ssize_t n = joined.read(buf, 8).await();  // n == 5, buf = "hello"
```

## Example — `co_await` (C++20)

```cpp
auto halves = xpp::io::simplex(256);
auto joined = xpp::io::join(std::move(halves.first), std::move(halves.second));

co_await joined.write("hello", 5);
char buf[8];
ssize_t n = co_await joined.read(buf, 8);  // n == 5, buf = "hello"
```

## How it works

`Join<R, W>` stores the reader and writer by value and is move-only. `read()` delegates to the inner reader; `write()`, `flush()`, and `close()` delegate to the inner writer. The wrapper contains ownership but does not wrap the returned promise, so do not move or destroy `Join` while a returned promise is pending. The reader and writer must be movable and, when used with their respective operations, provide the corresponding methods. C++20 adds concept constraints without changing the interface.

## API Reference

| Method | Returns | Description |
| ------ | ------- | ----------- |
| `join(reader, writer)` | `Join<R, W>` | Combine reader and writer into one type; C++20 concepts, C++11 duck typing |
| `Join::read(buf, len)` | `Promise<ssize_t>` | Forward to inner reader |
| `Join::write(buf, len)` | `Promise<ssize_t>` | Forward to inner writer |
| `Join::flush()` | `Promise<void>` | Forward to inner writer |
| `Join::close()` | `void` | Forward to inner writer |

## Usage Examples

### Combine simplex halves — `.await()`

```cpp
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>

auto halves = xpp::io::simplex(256);
auto conn = xpp::io::join(std::move(halves.first), std::move(halves.second));

conn.write("ping", 4).await();
char buf[8];
ssize_t n = conn.read(buf, 8).await();  // n == 4, reads "ping"
```

### Combine simplex halves — `co_await` (C++20)

```cpp
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>

auto halves = xpp::io::simplex(256);
auto conn = xpp::io::join(std::move(halves.first), std::move(halves.second));

co_await conn.write("ping", 4);
char buf[8];
ssize_t n = co_await conn.read(buf, 8);
```

### Feed a reader into a separate writer — `.await()`

```cpp
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>

auto pipe = xpp::io::simplex(256);
auto writer = std::move(pipe.second);
writer.write("payload", 7).await();
writer.close();

auto conn = xpp::io::join(std::move(pipe.first), xpp::io::sink());
auto data = xpp::io::read_all(conn).await();
(void)data;
```

### Feed a reader into a separate writer — `co_await` (C++20)

```cpp
#include <xpp/io/join.h>
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/utils.h>

auto pipe = xpp::io::simplex(256);
auto writer = std::move(pipe.second);
co_await writer.write("payload", 7);
writer.close();

auto conn = xpp::io::join(std::move(pipe.first), xpp::io::sink());
auto data = co_await xpp::io::read_all(conn);
(void)data;
```
