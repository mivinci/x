# Channels

xpp provides five channel primitives in `xpp::sync`, plus the `Notify` notification primitive:

| Channel | Pattern | Capacity | Use Case |
| --------- | --------- | ---------- | ---------- |
| [oneshot](oneshot.md) | 1→1, single-use | 1 | Deferred result, async callback |
| [mpsc](mpsc.md) | M→1 | bounded / unbounded | Work queues, task dispatch |
| [broadcast](broadcast.md) | M→N | bounded | Event fan-out, shutdown signals |
| [watch](watch.md) | M→N | 1 (latest) | Configuration hot-reload, state observation |
| [notify](notify.md) | — | — | Wake-up signal, barrier coordination |

## Choosing a channel

```text
                         One value?
                        /         \
                      yes          no
                      │             │
                  Single-use?    All consumers
                 /          \    see all values?
               yes          no   /          \
               │            │   yes         no
           oneshot       watch   │           │
                              broadcast    mpsc
```

- **oneshot**: Send a single value once. Think "async return value".
- **watch**: Keep only the latest value. Think "config that changes over time".
- **broadcast**: Every consumer sees every value. Think "event stream".
- **mpsc**: Each value consumed exactly once. Think "work queue".

The headers and the `.await()`/`.then()` APIs are C++11-compatible. Stackful
`xpp::fiber()` requires `XPP_FIBER`, and `co_await` requires C++20. The C++11
examples below avoid structured bindings so they compile as documented.

Value requirements:

- `broadcast::channel` and `watch::channel` require a copy-constructible `T`;
  `watch` copies its initial value into shared storage and `broadcast` copies
  each retained value out to its receivers.
- `oneshot` and `mpsc` require move-constructible `T`; no copy is required.
- `Notify` carries no value.

## Thread safety

All channels support both single-threaded and multi-threaded usage — shared
state uses `Arc<T>` (atomic refcount); the old `XPP_MT` switch was removed.
`mpsc`, `broadcast`, and `watch` senders are copyable and may be shared across
threads. `oneshot` is move-only (the sender can move to another thread), and
`Notify` can be shared across threads. `mpsc`, `broadcast`, and `watch`
receivers are single-consumer and move-only.

Multi-threaded test groups exist in each primitive's `*_test.cpp` file.

## RAII close

`mpsc`, `broadcast`, and `watch` close when the last sender handle is dropped
and wake blocked receivers; bounded `mpsc` also wakes blocked senders. For
`watch`, this closes the value stream, while `is_closed()` reports only whether
the active receiver count is zero (see [watch](watch.md)).
`broadcast` and `mpsc` expose `close()` for explicit shutdown. `oneshot` is
single-use and has no close operation: dropping its sender leaves a pending
receive unresolved. `Notify` is not a channel and has no sender or close
operation.
