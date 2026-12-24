# xpp::Stream 异步序列设计

2026-12-21，基于 `3ecd2b3`。核心、组合器、消费和首批协议适配器已实现。
公开入口见 [stream.h](../libxpp/xpp/stream.h) 和 [Stream 手册](../docs/libxpp/stream.md)。

`xpp::Stream<T>` 持有一个只能移动的游标。消费者用 `next()` 请求一项，组合器直接驱动
上游。这样，同一个消费函数可以处理通道消息、TCP 帧和 HTTP 数据块。每个源负责自己的
读进度和流量控制，调度、超时和任务取消复用现有 [Promise](../libxpp/xpp/promise/core.h)。

## 调用方式

C++11 可以直接组合数据源。下面从通道中取前八个非空块的长度。

```cpp
xpp::Stream<size_t> lengths(xpp::sync::mpsc::Receiver<xpp::Bytes> input) {
  return xpp::stream::from_receiver(std::move(input))
    .filter([](const xpp::Bytes &chunk) { return !chunk.empty(); })
    .map([](xpp::Bytes chunk) { return chunk.size(); })
    .take(8);
}
```

带错误的源使用 `Stream<Result<T, E>>`。用 `next_result()` 把错误提到外层，就能直接接上
现有的 `.map_ok()` 或 `.and_then()`。下面的 `next_size` 遇到零长度帧返回 `Ok(Some(0))`，
干净结束返回 `Ok(None)`，读取失败返回 `Err(e)`。

```cpp
xpp::Promise<xpp::io::Result<xpp::Option<size_t>>>
next_size(xpp::Stream<xpp::io::Result<xpp::Bytes>> &frames) {
  return frames.next_result().map_ok([](xpp::Option<xpp::Bytes> frame) {
    return std::move(frame).map([](xpp::Bytes data) { return data.size(); });
  });
}
```

C++20 可以把流按值移入协程。这里逐块写出内容，写完当前块才拉取下一块。
调用方负责让 `output` 活到操作结束。

```cpp
template <class Writer>
xpp::Promise<xpp::io::Result<void>>
forward_chunks(xpp::Stream<xpp::io::Result<xpp::Bytes>> input, Writer &output) {
  for (;;) {
    auto item = co_await input.next_result();
    if (item.is_err()) co_return xpp::err(std::move(item).unwrap_err());
    if (!*item) co_return xpp::ok;
    const auto &chunk = item->unwrap();
    auto sent = co_await xpp::io::write_all(output, chunk.data(), chunk.size());
    if (sent.is_err()) co_return sent;
  }
}
```

## 一次等待和整个流

| 操作 | 结果或约束 |
| --- | --- |
| `s.next()` | `Promise<Option<T>>`。每个 Promise 消费一次，`None` 表示永久结束。 |
| `s.next_result()` | 限 `Stream<Result<U, E>>`，返回 `Promise<Result<Option<U>, E>>`。成功类型为 `void` 时用 `xpp::Void` 占位。 |
| `xpp::timeout(ms, s.next())` | 外层 `None` 表示等待到期，`Some(None)` 表示结束，`Some(Some(t))` 表示已交付。 |
| `std::move(s).filter(f)` | 以 `const T &` 调用同步谓词。每个被过滤的输入都推进游标。 |
| `std::move(s).map(f)` | 把当前项作为右值交给同步函数，返回 `Stream<U>`。`U` 须为自有值，排除引用、`void` 和 `Promise`。 |
| `std::move(s).take(n)` | 最多交付 n 项。`take(0)` 直接释放上游，交付第 n 项时立即释放上游。 |
| `std::move(s).fold(seed, f)` | 返回 `Promise<A>`，依次调用同步函数 `f(A, T) -> A`。空流返回初始值。 |
| `xpp::stream::merge(std::move(a), std::move(b))` | 两个同类型输入交错交付，返回 `Stream<T>`。 |
| `xpp::stream::zip(std::move(a), std::move(b))` | 按序配对，返回 `Stream<std::pair<A, B>>`。 |
| `std::move(s).for_each(f)` | 顺序消费，前一项的异步处理结束后再拉取。 |
| `std::move(s).for_each_concurrent(k, f)` | 同一任务上并发处理至多 k 项。k 为零时，在转移输入前抛 `std::invalid_argument`。 |

- 元素由值持有，支持移动专用类型和嵌套 `Option`。用 `xpp::Void` 表示单个无载荷事件。
  `Some(Err(e))` 也占用 `take(n)` 的一项，是否还有下一项由源决定。`next_result()` 只转换
  同一次读取的返回类型。[try_next](../libxpp/xpp/promise/utils.h) 已用于依次尝试候选项。
- 调用 `next()` 时保活游标，首次 poll 才拉取。允许先创建多个请求，按实际轮询顺序取值。
  已有挂起请求时，另一请求的首次 poll 抛 `std::logic_error`，原请求仍可继续。
- 移动或销毁流句柄后，已创建的请求仍有效。组合或消费整条流前，所有请求都须完成或释放，
  包括尚未轮询的请求。这能防止旧请求绕开后加的 `filter` 或 `take`。使用已移出的流、
  组合仍有请求的流或把同一游标传入两次，都在转移任何输入前抛 `std::logic_error`。
- 返回 Ready 时立即解除独占并释放请求持有的游标引用。即使 [then](../libxpp/xpp/promise/node.h)
  或 [all](../libxpp/xpp/promise/combinators.h) 仍持有已完成的节点，下游也能立刻再读。
  已交付的项随外层操作一起被丢弃时，游标继续向前。挂起时丢弃请求则撤销本次等待，
  保留流已取得的进度。最后一个持有者退出时释放源及其资源。
- 流及其请求由同一消费线程串行驱动，绑定循环的源在所属线程清理。跨线程输入交给通道。
  阻塞等待因缺少所属循环触发 `BlockingAwaitError` 时，保留原 Promise 和进度供重试。
  流内回调抛出的异常和源的异常拒绝沿 Promise 传播，出错的管线释放上游并终止。
  绑定循环的源在所属循环销毁时报告 `TaskCancelled`。重叠轮询只拒绝违规的请求。

## 内部驱动与调度

公开入口用一个一次性的 [PromiseNode](../libxpp/xpp/promise/node.h)。
内部源可反复执行 `poll_next(cx, budget) -> Option<Option<T>>`。
外层空表示 Pending，返回前须登记唤醒、调用 `cx.reschedule()` 或向阻塞等待者报告循环不匹配。
外层有值、内层空表示 EOF，游标随即释放源，后续读取直接给出 EOF。

- [`Arc<StreamCursor<T>>`](../libxpp/xpp/stream/source.h) 固定游标地址。游标单独记录活跃请求和未完成请求数。
  用 `Own` 持有擦除具体类型的源，沿用 [JoinSet](../libxpp/xpp/task/join_set.h) 的对齐分配方式。
  组合时转移内部源，直接逐层 poll，避免每层每项都创建新的 Promise。
- 丢弃挂起请求时先沿管线执行 `detach()`，再解除独占。销毁挂起的 `recv()` 节点即可撤销
  [MPSC 唤醒登记](../libxpp/xpp/promise/waker.h) 或 [广播监听](../libxpp/xpp/sync/notify.h)。
  已入队的通知可能迟到，只能触发重新检查。跨次保留的操作需要稳定存储和可替换的 waker，
  `PromiseContext` 仅在本轮有效。
- 每个输入分支每轮拥有独立预算，沿单输入管线共享。每轮计 64 次源操作，过滤丢弃的值和
  分帧短读也计入。耗尽后请求重新调度，同轮内即使另一侧继续出值也须等到下一轮才能补充。
  预算覆盖连续的 `co_await s.next()`。独立的同步等待和重新调度开启新一轮，
  轮次标识在 [PromiseContext](../libxpp/xpp/promise/context.h) 内按需生成。
  `timeout(0, ...)` 只做一次 poll，过滤大量输入时仍可能因主动让出而到期。
- 多输入组合复用 [RacePoll](../libxpp/xpp/promise/combinators.h) 对各分支的循环检查。
  仅仍可推进当前操作的挂起分支参与判断。若还有本地分支可产生值、结束或报错，允许它继续。

## 背压和多输入组合

沿用 [有界遍历](../docs/libxpp/promise/combinators.md) 的处理函数约定。
`f` 返回 `Promise<void>` 或 `Promise<Result<void, E>>`，整个操作返回相同类型。
源的 `Result` 项完整交给 `f`，处理函数可以选择恢复，或返回 `Err` 使整批提前结束。

1. 只有空位才发起一次拉取。始终满足 `运行中的处理数 + 已预留的拉取数 <= k`，同一上游
   至多有一次未完成拉取。容量只约束当前消费阶段，传输队列、解码缓冲和单项字节数分别设限。
2. 每轮先检查已有处理，再尝试补位。等待上游期间也要轮询已启动的处理，否则上游沉默时
   子操作的失败会被永久遮住。每次唤醒复用原来的挂起操作。
3. 正常 EOF 停止拉取并等待所有处理结束。观察到首个处理错误时，先撤销拉取、释放其余子操作
   和源，再交付错误。独立派生的任务遵循 [spawn 的取消规则](../docs/libxpp/promise/executor.md)。
4. 按值保存可移动回调，作为左值调用并传入 `T &&`。接收 `const T &` 的处理函数可以借用
   槽位中的输入，直到返回的 Promise 结束。按值接收时，处理函数负责把参数移入异步操作。
   槽位地址须稳定，先销毁子 Promise，再释放输入。所有子操作都在回调对象之前销毁。
5. `merge(a, b)` 两侧都就绪时交替优先，任一侧结束后继续另一侧。交付时撤掉落选的等待。
   `zip(a, b)` 任一侧结束即结束，最多暂存一个未配对项。等待超时后保留它，另一侧最终
   结束时释放它。因此整个 `zip` 最多丢弃一个来自较长一侧的未配对项。

## 各数据源的提交点

适配器按值接管输入。调用方先结束对原对象的借用，包括已有的异步读和 `accept()`。

| 公开入口 | 流中的元素类型 |
| --- | --- |
| `xpp::stream::from_receiver(std::move(rx))` | 有界和无界 MPSC 产生 `T`，广播产生 `Result<T, sync::broadcast::RecvError>`。 |
| `xpp::net::incoming(std::move(listener))` | `io::Result<std::pair<net::TcpStream, net::SocketAddr>>` |
| `xpp::io::length_delimited(std::move(socket), max_frame_bytes)` | `io::Result<Bytes>`，显式指定单帧载荷上限。 |
| `std::move(body).into_stream()` | `http::Result<Bytes>` |

| 来源 | 取值与结束 | 等待被丢弃时 |
| --- | --- | --- |
| [mpsc](../libxpp/xpp/sync/mpsc.h) | 关闭且队列排空后结束。 | 撤销挂起的 `recv()`。唤醒后、再次 poll 前，消息还在队列中。 |
| [broadcast](../libxpp/xpp/sync/broadcast.h) | `Lagged` 交付一个错误项，下一次从现有队首继续。`Closed` 转为 EOF。 | 解除本次监听，保留订阅位置。 |
| [TCP 监听器](../libxpp/xpp/net/tcp.h) | 首次轮询才调用 `accept()`。首版遇到接收错误时交付一次 `Err` 并结束。 | 在所属循环上撤销仍在监听的请求。回调已交付时保留这一个结果，下一次先交付它。 |
| [长度前缀帧](../libxpp/xpp/io/length_delimited.h) | 四字节大端长度，空帧有效。恰在帧边界结束才是 EOF。 | 源持有帧头、已读偏移和载荷。中断后从已读位置继续。 |
| [HTTP Body](../libxpp/xpp/http/body.h) | 按顺序交付剩余切片和后续非空块。排空后交付原始 `http::Error` 一次，再结束。 | 保留 Body 和剩余切片。每个已出队块触发一次 drain，包括空块。 |

TCP 适配器和监听器需要在同一循环内共享挂起状态，才能区分回调前后的取消。用
[LoopRef](../libxpp/xpp/scheduler.h) 判断所属循环是否已关闭，再检查当前循环绑定。
HTTP 适配器直接接管 Body 状态，保留剩余切片、流量控制回调和原始错误。`Body::read()`
会把传输错误转换成 `io::Error`，转换后无法恢复 HTTP 错误类别和消息。

帧头或载荷截断返回 `UnexpectedEof`，长度超过上限返回 `LimitExceeded`。先检查长度再扩容，
载荷缓冲区的 `Vec::try_resize` 失败时返回 `OutOfMemory`。终止错误只交付一次。
单次 [read_exact](../libxpp/xpp/io/utils.h) 把偏移保存在自己的节点里，丢弃后从头重建会
破坏帧边界。首版支持 TCP。接入其他 Reader 前要验证取消时已读取的字节归属、底层借用
结束的时刻，以及能否撤销唤醒登记。

## 实现与验收

1. [核心](../libxpp/xpp/stream/core_test.cpp) 和 [通道](../libxpp/xpp/stream/receiver_test.cpp)
   覆盖延迟轮询、重叠请求、移动和销毁、超时后重读、错误恢复、持续 EOF、跨线程发送和调度公平性。
2. [消费](../libxpp/xpp/stream/consume_test.cpp) 和 [组合](../libxpp/xpp/stream/combine_test.cpp)
   覆盖满载停拉、上游挂起时子项失败、取消后槽位回收、移动专用项配对、已结束的输入和切换循环后重试。
   有界消费每准入 64 项便让事件循环处理已完成任务，避免清理回调持续积压。
3. [分帧](../libxpp/xpp/io/length_delimited_test.cpp) 和 [监听](../libxpp/xpp/net/incoming_test.cpp)
   用 TCP 回环验证逐字节取消、空帧、截断、超限和接收回调前后取消。
   [HTTP 数据块](../libxpp/xpp/http/body_stream_test.cpp) 覆盖剩余切片、背压和传输错误。
   [回显服务](../libxpp/examples/framed_echo.cpp) 和 [批量请求](../libxpp/examples/http_batch.cpp)
   分别演示接入控制与按块汇总。

## 后续扩展的触发条件

- 当有第二种帧格式时再提取公共解码接口。
- 需要 [JoinSet](../docs/libxpp/promise/tasks.md) 作为源时，先整体移入并封闭提交入口，让空组代表
  永久结束。还需约定如何保留单个任务抛错后继续领取其余结果的能力。
- [WebSocket](../libx/x/http/ws.h) 和 [SSE](../libx/x/http/client.h) 的回调数据只在回调期有效。
  接入前先确定有界存储和满载行为。需要无损背压时，底层须能暂停与恢复，或使用可暂停的 HTTP
  数据块增量解析 SSE。

## 独立原型的验证记录

macOS arm64、Apple Clang、OpenSSL 下，9 个独立程序分别以 C++11、C++20、C++20 + ASan
和 C++20 + TSan 编译运行，36 组全部通过。示例从本文提取，协程部分仅在 C++20 下运行。
实验使用了运行时头文件的临时副本，加入调度轮次、分支检查以及 TCP 和 Body 的内部访问。

- 向已就绪的流连续发起 257 次独立的零超时读取，游标累计计数导致 4 次误超时，按轮次计数后为 0。
  在 `merge` 一侧持续过滤、另一侧持续交付时，其他任务首次运行前被过滤的项从 4,160 降到 64。
- 并发上限设为 37，处理 300 个只可移动、按 128 字节对齐的值。回调跨挂起借用输入，
  峰值为 37。满载时重复唤醒 32 次，上游队列仍保留下一项。
- TCP 回环中，丢弃回调已交付的 `accept()` 会使首个客户端读到 EOF。保留结果后两个连接
  按序交付。分帧在四字节头和五字节载荷的八个中间位置逐字节中断后恢复，后续空帧和相邻帧均完整。
