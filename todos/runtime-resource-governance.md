# Runtime 资源治理与可观测性

2026-12-29 待办。[路线图第 6 项](xpp-roadmap.md#下一阶段)。当多个可迁移的异步负载
在同一 Runtime 上互相干扰时，先定位排队和资源占用，再决定隔离策略。

- [ ] 在固定 worker 数和请求速率下，逐项给低延迟 HTTP 服务叠加后台批处理、
  WebTransport 文件传输、定时任务和数据库访问。以[有界阻塞线程池](../docs/libxpp/promise/benchmarks.md#https-with-a-bounded-blocking-pool)
  和 [Service 准入](../docs/libxpp/service.md#admission-and-cancellation)为现有对照。
- [ ] 通过 [Flight Recorder](../docs/libxpp/tracing.md#flight-recorder)按工作负载归因，
  分别统计排队、轮询、挂起时间、活跃任务与在途字节。单独测 CPU 时间和观测开销。
- [ ] 根据瓶颈评估并发与内存配额、公平调度、分组窃取及空闲算力借用。验收前台 P99、
  定时器延误、后台持续进度和总吞吐，同时复测[单线程](single-thread-pinned-queue.md)
  与[多线程调度](multithreaded-scheduler.md)的无竞争成本和取消后的资源归还。
