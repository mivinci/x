# xpp 后续项目

2026-12-31 更新。Service、多核网络与反向代理已合并，
[压测记录](../libxpp/bench/http/README.md#多核对照结果)覆盖两套系统和四档 worker 数。
后续优化见[HTTP 服务与反向代理性能差距](http-performance-gaps.md)。
确定性并发模拟、Runtime 有界阻塞任务和原生 gRPC 已合并。
WebTransport 已完成浏览器和原生客户端联测，剩余的[性能差距](webtransport-performance-gaps.md)
已记录。分布式 Tracing 已接入 HTTP、gRPC、Flight Recorder 和 OTLP，
并与 [Runtime Builder](../docs/libxpp/promise/executor.md#start-a-runtime) 一起合并。

## 下一阶段

第 1 项的[组件化构建与发行包](../docs/packages.md)和第 2 项的
[SQL 公共接口与三套驱动](../docs/libxpp/sql.md)均已通过 macOS 和 Linux ARM64 实测。
其他方向按下表跟进。

| 顺序 | 待办 | 第一项验收 |
| --- | --- | --- |
| 1 | [模块化与独立发行](component-packaging.md) | 仓库外的 C++11 工程只选 Runtime，在缺少 HTTP 和 RTC 依赖的环境里完成安装、链接和运行。 |
| 2 | [异步数据库客户端](async-database-clients.md) | PostgreSQL、SQLite 和 MySQL 共用查询、事务、流与追踪接口。[压测记录](../libxpp/bench/sql/README.md)覆盖单行及流式读取。Redis 单独设计。 |
| 3 | [服务生命周期与无损升级](service-lifecycle.md) | 持续请求期间完成服务切换，已接收的请求正常结束，新进程启动失败时旧进程继续服务。 |
| 4 | [从 Flight Recorder 快照复现故障](trace-to-simulation.md) | 从一次请求超时提取模拟条件，找到触发同一断言的调度序列，在 CI 中重放。 |
| 5 | [下一代异步 I/O 后端](native-io-backends.md) | 用相同的文件传输、代理和 UDP 负载验证新旧后端的正确性与成本。 |
| 6 | [Runtime 资源治理与可观测性](runtime-resource-governance.md) | 在同一 Runtime 上定位后台任务对前台请求的影响，验证限额下的尾延迟和后台进度。 |

2027-01-02 [Runtime 原生测试框架](runtime-native-testing.md)已覆盖 libx、libxpp 和
xpp-check。同步、Promise 和协程用例共用 `TEST` 入口，见[测试手册](../docs/libxpp/testing.md)。

2026-12-31 [WebRTC DataChannel](../docs/libxpp/rtc.md) 已进入默认构建，旧 P2P 模块已移除。
用 `-DX_COMPONENTS='rtc;net'` 单独构建 C++11 驱动，或用 `-DX_COMPONENTS=rtc` 构建 C99 协议栈。
Chrome、Firefox、双端中继和 Drop 断线续传的验证结果见[实施进度](rtc-transport.md#实施进度)。
原生 DTLS 协议层列入[后续评估](rtc-transport.md#后续评估)。

## 已实现的七个方向

| 顺序 | 方向 | 要解决的问题 | 第一项验收 |
| --- | --- | --- | --- |
| 1 | [Service](../docs/libxpp/service.md) | HTTP、RPC 和普通异步函数如何共享一套请求级背压和故障处理策略？ | [C++11 示例](../libxpp/examples/service.cpp)组合并发上限、有界排队、过载拒绝、截止时间、指数退避和轮询。[策略测试](../libxpp/xpp/service/limits_test.cpp)覆盖限流、熔断和取消回收，[HTTP 测试](../libxpp/xpp/http/service_test.cpp)覆盖 H1/H2/H3。[基准](../libxpp/bench/service_bench.cpp)测量就绪与挂起路径。 |
| 2 | [多核网络与反向代理](multicore-network-services.md) | 怎样让多个核心处理热点流量并控制长计算带来的尾延迟？ | [流式代理](../docs/libxpp/http/proxy.md)共享上游连接池与准入，已验证 TLS、负载均衡、排空、[单连接 H2 并行](../libxpp/xpp/http/dispatch_test.cpp)和[按 QUIC 连接 ID 分发](../libx/x/quic/dispatcher.c)。 |
| 3 | [确定性并发模拟](../docs/libxpp/promise/simulation.md) | 如何复现网络故障、任务唤醒、超时和取消之间的竞态？ | 已接入多节点、共享时钟、TCP、UDP、DNS 和[失败重放](../libxpp/xpp/test/simulation/explore_test.cpp)。[代理测试](../libxpp/xpp/test/simulation/proxy_test.cpp)覆盖过载、取消和 H2 多流，[生命周期测试](../libxpp/xpp/test/simulation/lifecycle_test.cpp)验证宕机、重启和客户端恢复。 |
| 4 | [Runtime 资源隔离](../docs/libxpp/promise/executor.md#run-blocking-tasks) | 如何在同一 Runtime 上给网络和同步计算分别分配资源？ | `spawn_blocking` 复用有界线程池，接入作用域取消、清理和 Flight Recorder。已复测[四线程 HTTPS 与长计算](../docs/libxpp/promise/benchmarks.md#https-with-a-bounded-blocking-pool)的 P99、CPU 和排队时间。 |
| 5 | [原生 RPC 与 gRPC](../docs/libxpp/grpc.md) | 跨语言服务如何表达类型、截止时间和双向流？ | 通过 HTTP/2 trailers、原生 proto3 编解码和生成代码提供四种 RPC，支持 C++11 无异常构建、服务发现、轮询、准入和追踪。[模拟测试](../libxpp/xpp/test/simulation/grpc_test.cpp)覆盖取消和写阻塞时的截止时间。[互通与性能记录](../libxpp/bench/grpc/README.md)涵盖 XPP、grpc-go 和 tonic。 |
| 6 | [WebTransport](../docs/libxpp/webtransport.md) | 浏览器怎样同时使用可靠流和允许丢失的实时消息？ | 已接入 QUIC DATAGRAM、HTTP Datagram、会话管理及单双向流。[Drop](../libxpp/examples/drop.cpp) 验证了多流下载、上传、进度、取消与续传。[互通和压测](../libxpp/bench/webtransport/README.md)覆盖独立对端、丢包和背压。 |
| 7 | [分布式 Tracing](../docs/libxpp/tracing.md#distributed-tracing) | 如何从一次跨服务请求定位到下游进程中的任务和 I/O？ | [三进程联测](../libxpp/bench/tracing/test_distributed.py)验证 HTTP 和 gRPC 并发分支的 W3C 上下文、父子关系及本地任务。支持[多进程离线报告](../docs/libxpp/tracing.md#follow-a-request-across-processes)和[异步 OTLP 导出](../docs/libxpp/tracing.md#export-spans-with-otlp)。[压测](../libxpp/bench/http/README.md#分布式-tracing-开销)覆盖五种配置。 |

## 已有基础

- 同步计算使用独立的阻塞线程。等多个可迁移的异步工作负载需要共享同一 Runtime
  且互相干扰时，再评估分组窃取、空闲算力借用和分组内存配额。

- [Service](../docs/libxpp/service.md#tracing-and-cost) 已接入 Tracing 与 Flight Recorder。
  手册记录了单次调用、批量提交、挂起与分配次数的基准条件和结果。
- [Runtime 多线程调度](multithreaded-scheduler.md)支持任务迁移、跨线程唤醒和固定执行器。
  [结构化并发](../docs/libxpp/promise/structured.md)负责子任务、截止时间、取消和清理。
  [单线程固定任务队列](single-thread-pinned-queue.md)待测本地入队成本、跨线程顺序和公平性。
- [原生 HTTP 客户端](native-http-client.md)统一 H1/H2/H3 的连接池和背压。
  [客户端测试](../libxpp/xpp/http/client_test.cpp)和[跨 worker 测试](../libxpp/xpp/http/client_runtime_test.cpp)覆盖复用与取消。
- [Tracing 与 Flight Recorder](../docs/libxpp/tracing.md#flight-recorder)提供进程内事件、慢请求快照和离线任务分析。
  [HTTP 基准](../libxpp/bench/http/README.md)记录采样与全量录制的测量方法。

原生客户端和 WebTransport 的协议依赖与已有验证见 [QUIC 和 HTTP/3 设计](quic-and-http3.md)。
具体优化继续按[路由匹配](router-o-n-match-to-trie.md)和[请求分配](http-server-per-request-allocations.md)各自的基准决定。
