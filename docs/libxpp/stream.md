# Stream

A move-only `xpp::Stream<T>` delivers one owned value per pull.
`next()` returns a [Promise](promise/) of `xpp::Option<T>`.
A value advances the cursor. `None` marks permanent end of stream.

## A first pipeline

This complete C++11 program sums the first two positive values in a channel
after doubling each one. The receiver closes as soon as `take(2)` delivers
the second value, even though the sender is still alive.

```cpp
#include <cstdio>
#include <initializer_list>
#include <utility>

#include <xpp/stream.h>

int main() {
  auto messages = xpp::sync::mpsc::channel<int>(4);
  for (int value : {2, -1, 3, 4}) {
    if (!messages.first.try_send(value)) return 1;
  }

  auto total = xpp::stream::from_receiver(std::move(messages.second))
    .filter([](const int &value) { return value > 0; })
    .map([](int value) { return 2 * value; })
    .take(2)
    .fold(0, [](int sum, int value) { return sum + value; });

  std::printf("%d\n", total.await()); // 10
}
```

Constructing this pipeline transfers ownership. The first poll of the
terminal promise starts pulling. Move a named stream into a stage with
`std::move(input).take(n)`. Call `input.next()` directly to keep pulling by hand.

## Sources

Include `<xpp/stream.h>` for channel adapters, `merge` and `zip`. The TCP
and HTTP adapters live with their protocols. Finish any direct read, receive
or accept before moving its owner into a stream.

| Source | Item type | End of stream |
| --- | --- | --- |
| [Bounded or unbounded MPSC](channels/mpsc.md) via `xpp::stream::from_receiver(std::move(rx))` | `T` | Closed and drained |
| [Broadcast](channels/broadcast.md) via the same function | `xpp::Result<T, xpp::sync::broadcast::RecvError>` | Closed and drained |
| [TCP listener](net/tcp.md#incoming-connections) via `xpp::net::incoming(std::move(listener))` | `xpp::io::Result<xpp::Pair<xpp::net::TcpStream, xpp::net::SocketAddr>>` | After an accept error |
| [TCP frames](net/tcp.md#length-prefixed-frames) via `xpp::io::length_delimited(std::move(socket), max_frame_bytes)` | `xpp::io::Result<xpp::Bytes>` | EOF at a frame boundary or after an error |
| [HTTP body](http/body.md#reading-chunks) via `std::move(body).into_stream()` | `xpp::http::Result<xpp::Bytes>` | Buffered data and any final transfer error have been delivered |
| [WebSocket](http/websocket.md) via `socket.messages()` | `xpp::ws::Result<xpp::ws::Message>` | Queued message and any terminal close error have been delivered |
| [Server-sent events](http/sse.md) via `xpp::sse::decode(std::move(body))` or `xpp::sse::subscribe(url)` | `xpp::http::Result<xpp::sse::Event>` | End of one decoded body, or subscription termination after HTTP 204, exhausted retries or a terminal error |

## Errors and end of stream

For `Stream<Result<U, E>>`, `next_result()` returns
`Promise<Result<Option<U>, E>>`. This lets you use
[`map_ok` or `and_then`](promise/then.md) on a single pull. The following
C++11 helper reads one length-prefixed frame. An empty frame yields
`Ok(Some(0))`. EOF yields `Ok(None)`. A truncated frame yields
`Err(UnexpectedEof)`.

```cpp
#include <cstddef>
#include <utility>

#include <xpp/io/length_delimited.h>

xpp::Promise<xpp::io::Result<xpp::Option<size_t>>>
next_size(xpp::Stream<xpp::io::Result<xpp::Bytes>> &frames) {
  return frames.next_result().map_ok([](xpp::Option<xpp::Bytes> frame) {
    return std::move(frame).map([](xpp::Bytes data) { return data.size(); });
  });
}
```

An `Err` counts as one item. A broadcast receiver can report `Lagged` and
then continue with the oldest available value. TCP and HTTP report a
terminal error once. A successful `Result<void, E>` produces
`Ok(Some(xpp::Void{}))` so a successful event is distinct from EOF.

## Pulls, timeouts and ownership

You can create several requests in advance. Poll order determines which
one gets the next value. Only one request may be pending. Polling another
one while the first is pending raises `std::logic_error` on the second.
A completed request releases the cursor before its `.then()` callback runs.

A pull keeps the cursor alive when you move or destroy the stream handle.
Finish or drop every outstanding pull, including unpolled promises, before
moving a stream into a stage. Using a moved-from stream or passing the same
stream twice to a combinator raises `std::logic_error`.

[`xpp::timeout(ms, input.next())`](promise/timers.md) distinguishes three outcomes.

| Result | Meaning |
| --- | --- |
| `Some(Some(value))` | The pull delivered a value. |
| `Some(None)` | The stream ended. |
| `None` | The deadline won. The next pull can resume. |

Dropping a pending pull detaches its wait. Already-filtered values stay
consumed. A TCP decoder keeps its partial frame, a listener keeps a peer
already accepted by its callback, and `zip` keeps its unpaired value.
Discarding a result after the pull completed leaves the cursor advanced.
Dropping the final handle and request releases the source.

Drive the cursor and its requests serially on the consumer thread. Use a
channel for cross-thread producers. Drive and release TCP sources on their
owner thread. To handle loop shutdown, use `s.next().into_result()` and
check for `AsyncError::Cancelled`. A failed source ends the pipeline.
Blocking [`.await()`](promise/await.md) on the wrong loop is fatal by default.
With [xpp exceptions enabled](promise/error.md#choose-an-exception-mode),
you can catch `BlockingAwaitError` and retry the named promise on the required loop.

## Transform and combine

| Operation | Behavior |
| --- | --- |
| `std::move(s).filter(predicate)` | Inspect each `const T &` synchronously and forward matching items. |
| `std::move(s).map(fn)` | Pass each item as an rvalue and return a stream of the owned values computed synchronously by `fn`. |
| `std::move(s).take(n)` | Release the input on delivery of item n. A zero limit releases it immediately. |
| `std::move(s).fold(seed, fn)` | Reduce in order with a synchronous `fn(accumulator, item)`. The resulting promise returns the seed for an empty stream. |
| `xpp::stream::merge(std::move(a), std::move(b))` | Interleave two streams of the same type. Alternate priority when both are ready. Continue with the survivor after one ends. |
| `xpp::stream::zip(std::move(a), std::move(b))` | Return a stream of `xpp::Pair<A, B>`. End with the shorter input and release at most one unpaired item from the longer one. |

Each input gets a separate budget of 64 source operations per scheduler
turn. Short TCP reads, skipped empty HTTP chunks and rejected filter
inputs count toward it. A run of immediate pulls can yield even inside a
coroutine. A zero-duration timeout allows only one poll.

## Sequential and concurrent consumers

Use `for_each(fn)` to finish each asynchronous visit before pulling again.
`for_each_concurrent(limit, fn)` overlaps visits on the calling task. A
positive limit bounds the total of active visits and the single possible
pending pull. At capacity the source waits for a slot. Zero raises
`std::invalid_argument` before consuming the stream.

The visitor returns `Promise<void>` or `Promise<Result<void, E>>`. The
whole traversal returns the same type. For a fallible stream, the visitor
receives the entire `Result` item and can choose how to handle each error.
EOF waits for all active visits. The first observed visitor error releases
the pending pull, sibling operations and source before delivering the
error. [Independently spawned tasks](promise/executor.md) have their own
cancellation handles.

A visitor taking `const T &` may borrow that item until its promise finishes.
A by-value visitor moves the item into its asynchronous work. Callbacks are
stored by value and invoked as lvalues. Move-only callbacks are supported.

This C++20 consumer writes each decoded frame to a borrowed writer. The
caller keeps the writer alive until the returned promise completes or is
dropped. Sequential processing preserves byte order.

```cpp
#include <utility>

#include <xpp/io/length_delimited.h>
#include <xpp/io/utils.h>

template <class Writer>
xpp::Promise<xpp::io::Result<void>>
forward_frames(xpp::net::TcpStream socket, Writer &output) {
  auto frames = xpp::io::length_delimited(std::move(socket), 1024 * 1024);
  for (;;) {
    auto item = co_await frames.next_result();
    if (item.is_err()) co_return xpp::err(std::move(item).unwrap_err());
    if (!*item) co_return xpp::ok;
    const auto &frame = item->unwrap();
    auto sent = co_await xpp::io::write_all(output, frame.data(), frame.size());
    if (sent.is_err()) co_return sent;
  }
}
```

The [example programs](./#build-the-example-applications) use
`incoming().for_each(...)` to control session admission and
`into_stream().fold(...)` to count response bytes.
