# xpp 后续项目

2026-12-24 更新。Runtime 多线程调度、[结构化并发](../docs/libxpp/promise/structured.md)
和原生 HTTP 客户端已在工作区实现。其余方向按实际需求排期。

| 顺序 | 方向 | 要解决的问题 | 第一项验收 |
| --- | --- | --- | --- |
| 1 | [Runtime 多线程调度](multithreaded-scheduler.md) | 怎样让空闲 worker 接手可运行任务，同时保留依赖特定线程的任务？ | 先验证任务倾斜、跨线程唤醒、取消和退出，再用[多核网络服务](multicore-network-services.md)验证连接分发与实际扩展能力。 |
| 2 | [原生 HTTP 客户端](native-http-client.md) | 如何统一 H1/H2/H3 的连接池、背压与请求重放，并移除 libcurl 依赖？ | 在[客户端测试](../libxpp/xpp/http/client_test.cpp)和[跨 worker 测试](../libxpp/xpp/http/client_runtime_test.cpp)中检查传输、复用与取消，按实际协议对照吞吐、尾延迟与缓冲峰值。 |
| 3 | WebTransport | 浏览器应用需要同时使用可靠流和允许丢失的实时消息时，如何复用现有 QUIC 与 H3？ | 接入 QUIC DATAGRAM、HTTP Datagram 和会话管理，在 [Drop](../libxpp/examples/drop.cpp) 中验证多流传输、进度消息、取消与浏览器互通。 |
| 4 | RPC 与 gRPC | 跨语言服务需要类型化调用、截止时间和双向流时，如何映射到 Promise 与 Stream？ | 从 HTTP/2、Protobuf 和一个跨语言一元调用起步，验证 trailers、状态码与取消，再扩展到客户端流、服务端流和双向流。 |
| 5 | 结构化并发 | 请求派生多项任务时，谁负责传播超时、取消兄弟任务并等待清理？ | 基于 [JoinSet](../docs/libxpp/promise/tasks.md) 和 [CancellationToken](../docs/libxpp/channels/cancellation_token.md)，验证首个错误、父任务取消及跨循环退出。 |
| 6 | Tracing 与运行时可观测性 | 当一次请求变慢时，如何区分排队、任务调度、I/O 等待和背压？ | 用一条慢请求串起任务、连接和流，在[现有基准](../libxpp/bench/http/README.md)中分别测量关闭追踪、采样和全量记录的开销。 |

原生客户端和 WebTransport 的协议依赖与已有验证见 [QUIC 和 HTTP/3 设计](quic-and-http3.md)。
具体优化继续按[路由匹配](router-o-n-match-to-trie.md)和[请求分配](http-server-per-request-allocations.md)各自的基准决定。
