# 调用线程驱动的 Runtime 如何降低本地入队开销

2026-12-29，待验证。下次优化单线程短任务或修改固定任务队列时，先测量同线程
入队与出队的成本，再决定是否引入定长环形队列。

## 现状

`Runtime::builder().build()` 由调用线程驱动。`Runtime::spawn`、循环内的
`xpp::spawn` 和 `xpp::spawn_local` 共用该循环的固定任务 FIFO。
其他线程也可以通过 `Executor` 向它提交任务。[当前入队路径](../libx/x/base/scheduler.c)
即使在所属线程上也会执行 [MPSC 队尾的原子交换](../libx/x/base/mpsc_private.h)。
队列节点已经嵌入任务中，待测的是同步和访存成本。

显式设置 `.workers(1)` 会启动独立线程，走[共享调度器](multithreaded-scheduler.md)。
该模式与四 worker 一起作为回归对照。已有的[共享任务提交优化](scheduler-submit-lock.md)
单独记录。

## 实验与验收

- [ ] 在[现有基准](../libxpp/bench/scheduler_bench.cpp)中交替运行
  `BM_LocalSpawn`、`BM_LocalBatch`、`BM_LocalWake`、`BM_LocalExecutor`。
  补测默认 Runtime 在同一次 `block_on` 内连续派生、`yield_now` 和跨线程唤醒。
  将启动和关停移出计时区间，分别测队列操作与端到端耗时。
- [ ] 对照现有 MPSC 和仅所属线程读写的定长 FIFO。远端提交与溢出复用 MPSC。
  按[固定队列契约](../libx/x/base/scheduler.h)保留入队先后关系。用同步信号让
  本地 A、远端 B、本地 C 依次完成提交，再驱动循环，验证派发顺序为 A、B、C。
  单纯定期轮询远端队列可能让 C 越过 B。
- [ ] 覆盖容量边界、反复回绕、溢出后再入队、嵌套派发、取消与关停。所有已接收节点
  每次入队只派发一次，销毁时剩余节点以 `closing=true` 交还。检查就绪判断、
  休眠唤醒和模拟重放是否覆盖两条路径。持续本地负载下，远端任务、定时器与 I/O
  都要能推进。复跑[原生调度器](../libx/x/base/scheduler_test.cpp)和
  [执行器测试](../libxpp/xpp/executor_test.cpp)，分别运行 ASan 和 TSan。
- [ ] 在 macOS 和 Linux 上固定工作量、编译参数和并发窗口，交错复测多轮。
  报告吞吐、单任务 CPU 时间、排队与远端唤醒 P99、定时器延误、分配次数和每个
  空闲循环增加的常驻内存。仅在本地收益稳定、顺序正确且其他路径无持续退化时采用。
