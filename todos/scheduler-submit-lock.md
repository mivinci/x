# 共享调度器的任务登记与唤醒

2026-12-26 完成实现。基线构建使用 `a739f9c`，与主线 `9d3f83b` 仅 CI 配置有差异。

## 动机

2026-12-25 在 M4 Pro 上测了 5 轮。每项计算 2,048 轮时，4 个 worker 在单生产者下加速
2.73×，在 4 个生产者下加速 2.18×。每批唤醒 64 项时，吞吐从单 worker 的 192 万项/秒
降到 4 个 worker 的 109 万项/秒。[初版调度器验收](multithreaded-scheduler.md#首版验收结果2026-12-23)
也记录了批量唤醒的开销。

原先 `xSchedulerSubmit` 在全局锁内登记任务，外部提交还在同一临界区入队和通知。
各 worker 完成任务时要竞争这把锁，C++ 运行时登记和移除任务也共用一把锁。
短任务频繁进出两层登记表，留给并行计算的时间随之减少。

两份登记覆盖的时间不同。X 跟踪 `xRunnable`，执行完最后一次 poll 和 finish 回调就能摘除。
XPP 还要等子任务退出和异步清理完成，发布结果前仍须响应取消。普通根任务可以延迟建树，
同时保留这两个完成时点。

## 实现

- **任务登记**　C 和 C++ 两层各用 16 个分片。每个提交线程轮流选片，任务迁移后仍从原片移除。
  C 层登记成功就承担清理责任，即使关停发生在入队前。停止接收或最后一个 worker 退出时，
  先取 `s->lock`，再按升序锁定各片。`Drain` 监听第一个非空分片，收到清空通知后重新检查全部分片。
- **领取与唤醒**　本地队列已有 256 槽单写者无锁 FIFO。多个 worker 运行、本地队列为空且就绪数
  至少为 16 时，一次持有 `consumer` 锁最多取两项，第二项放进本地队列供其他 worker 窃取。
  等待人数与通知标记共用一个原子字。发布者发现无人等待或已有通知在途就跳过全局锁。
  发布后的原子读改写与休眠前的二次检查配对，防止丢失唤醒。
- **关停**　C++ 运行时先关闭提交入口，再逐片等待正在登记的任务。协作取消时将任务移到同片的
  `cancelling` 链表，超时后可继续强制终止。正常完成会从所在链表摘除，取消和结果回调在锁外执行。
- **按需建树**　独立共享根任务先登记 waker，首次需要任务身份时再创建 `TaskState` 和
  `TaskTree`。`RootGate` 在根任务迁移时同步指针交接与取消请求。作用域、子任务、服务和
  `JoinSet` 成员仍在提交时建好任务关系。
- **定时器**　有 worker 的事件循环一次最多处理 16 项。定时器到期或距离到期只剩 1 ms 时，
  若有其他 worker 且共享任务已就绪，预算降为 2 项。其余近到期场景保留 4 项的预算。

## 验收数据（2026-12-26，Apple M4）

在 macOS 上使用 C++20、OpenSSL 和 Release 构建。关闭 tracing，交替运行基线和优化版。
每个版本分别计算各项指标的中位数。P99 先在每轮内计算，再跨轮取中位数。

### 固定总计算量

`BM_RuntimeScaling` 每组各测 24 次，总计 67,108,864 轮 xorshift，最多 64 项任务在途。
固定生产者数量，用 1 个 worker 的耗时中位数除以 4 个 worker 的耗时中位数得到加速比。

| 单任务轮数 | 生产者 | 基线 1→4 耗时 (ms) | 优化后 1→4 耗时 (ms) | 加速比 基线→优化后 |
| ---: | ---: | ---: | ---: | ---: |
| 2,048 | 1 | 111.13 → 48.79 | 109.41 → 35.76 | 2.28× → 3.06× |
| 2,048 | 4 | 137.61 → 54.82 | 127.66 → 38.23 | 2.51× → 3.34× |
| 8,192 | 1 | 99.04 → 28.68 | 98.30 → 27.78 | 3.45× → 3.54× |
| 8,192 | 4 | 99.68 → 30.72 | 98.45 → 28.97 | 3.25× → 3.40× |
| 32,768 | 1 | 93.87 → 27.99 | 93.81 → 27.50 | 3.35× → 3.41× |
| 32,768 | 4 | 94.27 → 28.23 | 93.98 → 27.69 | 3.34× → 3.39× |
| 131,072 | 1 | 92.59 → 26.39 | 92.42 → 26.22 | 3.51× → 3.52× |
| 131,072 | 4 | 92.76 → 26.43 | 92.49 → 26.15 | 3.51× → 3.54× |

每项 2,048 轮、4 个 worker 时，单生产者吞吐从 67.15 增至 91.63 万项/秒，排队 P99
从 84.77 降至 64.56 µs。4 个生产者的吞吐从 59.77 增至 85.72 万项/秒，排队 P99
从 120.90 降至 77.63 µs。

### XPP 提交路径

单独用同一个 `Runtime` 的 4 个 worker 交替跑两条路径。X 直接调用 `xSchedulerSubmit`，
通过轻量回调执行计算和发布结果。XPP 使用 `runtime.spawn(work).join()`。两条路径共用
`JoinState<uint64_t>`、`JoinOutput` 和 `JoinWait`，使用相同种子、计算量与在途窗口。
各测 24 次，互换先后顺序，计时后逐项核对返回值。这里返回计算结果，常规基准返回排队时长。

| 单任务轮数 | 生产者 | 基线 X / XPP (ms) | 优化后 X / XPP (ms) | XPP 多用时间相对 X 的比例 |
| ---: | ---: | ---: | ---: | ---: |
| 2,048 | 1 | 43.46 / 47.83 | 29.96 / 36.29 | 10.1% → 21.1% |
| 2,048 | 4 | 46.48 / 54.23 | 33.05 / 38.22 | 16.7% → 15.6% |
| 8,192 | 1 | 27.18 / 28.81 | 27.09 / 27.97 | 6.0% → 3.3% |
| 8,192 | 4 | 28.35 / 30.46 | 28.18 / 29.27 | 7.4% → 3.9% |
| 32,768 | 1 | 27.27 / 28.05 | 27.13 / 27.58 | 2.9% → 1.7% |
| 32,768 | 4 | 27.35 / 28.13 | 27.29 / 27.61 | 2.8% → 1.2% |
| 131,072 | 1 | 26.12 / 26.26 | 26.04 / 26.18 | 0.5% → 0.5% |
| 131,072 | 4 | 26.19 / 26.36 | 26.08 / 26.24 | 0.7% → 0.6% |

单生产者每项 2,048 轮时，X 用时缩短了 13.50 ms，XPP 缩短了 11.54 ms，两条路径
的差距从 4.38 增至 6.33 ms。两条路径都调用 `xSchedulerSubmit`。差值包含 XPP 的任务登记、
waker 绑定、任务上下文、取消与清理支持，以及这些操作对并行度的影响。

为单独估计 XPP 的贡献，固定优化后的 `libxbase`，每项 2,048 轮，交替运行下列三种
XPP 构建，各测 24 次。中间一版强制共享根任务在提交时建树，其余代码与最终版相同。

| 生产者 | 原版 XPP (ms) | 分片登记，立即建树 (ms) | 分片登记，按需建树 (ms) | 相对原版耗时降幅 |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 42.28 | 39.76 | 36.74 | 13.1% |
| 4 | 45.77 | 38.84 | 37.76 | 17.5% |

另在提交线程上统计 512 次普通根任务的 C++ 堆分配。对返回 `uint64_t` 的 16 字节计算对象，
`spawn` 从 6 次、872 字节降到 4 次、512 字节，`join` 另分配 1 次、40 字节。
两个版本的 C 层都会为 `xRunnable` 调用一次 `calloc`。

### 唤醒、混合负载与定时器

- `BM_RuntimeWake/Batch` 每组各 16 轮，每批唤醒 64 项。单 worker 从 249.9 增至
  312.1 万项/秒。4 个 worker 从 144.5 增至 186.0 万项/秒（+28.7%），低于 200 万项/秒
  的阶段目标。唤醒至恢复的 P99 从 35.27 降至 25.35 µs。
- `BM_RuntimeSubmit` 每组各 12 轮，每批提交 256 项，4 个 worker。均匀负载每项 2,048 轮，
  混合负载从第 1 项起每 17 项有 1 项跑 65,536 轮。

| 负载 | 吞吐（万项/秒） | 排队 P99 (µs) | 定时器延迟 P99 (µs) |
| --- | ---: | ---: | ---: |
| 均匀 | 78.82 → 93.80 | 206.92 → 211.29 | 47.58 → 27.73 |
| 混合 | 34.38 → 36.01 | 526.04 → 552.96 | 135.15 → 111.52 |

为区分单项排队与整批延迟，混合负载另测 20 轮，每轮 128 批。整批提交耗时中位数
从 92.06 降至 42.87 µs，提交结束时尚未启动的任务平均从 214.3 项增至 236.2 项。按每项自身的
提交时刻算，排队 P99 从 534.71 增至 553.40 µs。按同一批的起点算，任务启动 P99
从 618.50 降至 594.69 µs，整批完成 P99 从 785.88 降至 748.63 µs。

固定 Executor 的 `BM_RemoteExecutor` 和 `BM_RemoteWake` 各测 16 轮，耗时分别为
3.16 → 3.18 µs 和 2.28 → 2.37 µs。4 个 worker 的空闲唤醒另测 12 轮，P99 为
26.08 → 25.90 µs。空闲 CPU 各测 6 轮，占单核的 0.0215% → 0.0223%。

### 独立诊断

开启 tracing 后，2,048 轮和 8,192 轮两组共记录 40,960 个任务的 245,760 条事件，
每项从提交到完成的 6 个事件均配对，丢失数为 0。单生产者、4 个 worker、每项
2,048 轮时，同时执行 poll 的平均数量从 1.89 增至 2.56。同一 worker 上从任务完成
到下一次 poll 开始的间隔 P95 从 14.13 降到 1.46 µs。以上诊断独立于关闭 tracing 的计时。

### 正确性验证

macOS 五套配置通过 781 个 CTest 测试项，Linux ARM64 虚拟机四套配置通过 632 个。
覆盖 C++11 和 C++20、OpenSSL 和 mbedTLS、tracing 开关、ASan 和 TSan。Linux 使用
共享库，逐个检查导出符号。QUIC 和 HTTP/3 由 macOS 的 OpenSSL 配置覆盖。

在 macOS 的 TSan 和 ASan + UBSan 配置下，各将 80 个核心用例随机排序运行 35 轮，
共通过 5,600 次。另在登记完成、入队之前暂停提交线程，交错执行 Stop、Detach 与 Drain，
两套配置各运行 300 次，均只执行一次终止回调。

## 复测

安装 Google Test 和 Google Benchmark。若后者装在自定义前缀下，可在配置时用
`-Dbenchmark_DIR=...` 指定包含 `benchmarkConfig.cmake` 的目录。

```bash
cmake -B build-scheduler-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=20 -DX_TLS_BACKEND=openssl -DX_TRACING=OFF -DXPP_BUILD_BENCHMARKS=ON
cmake --build build-scheduler-release -j 5 --target \
  scheduler_bench xbase_test executor_test runtime_test task_state_test
ctest --test-dir build-scheduler-release --no-tests=error --output-on-failure \
  -R '^(xbase_test|executor_test|runtime_test|task_state_test)$'
```

下面的命令在一个版本上跑足每组次数，读取 `_median` 行。复现交替对照时，分别构建两版，
去掉 `--benchmark_report_aggregates_only=true`，固定计算量每次跑 3 轮，其余每次跑 2 轮。
每组轮流交换版本顺序，汇总各版本的原始迭代数据后取中位数。

```bash
bench=./build-scheduler-release/libxpp/xpp/scheduler_bench
"$bench" --benchmark_enable_random_interleaving=true --benchmark_report_aggregates_only=true \
  --benchmark_filter='^BM_RuntimeScaling/' --benchmark_repetitions=24 --benchmark_min_time=0.05s
"$bench" --benchmark_enable_random_interleaving=true --benchmark_report_aggregates_only=true \
  --benchmark_filter='^BM_RuntimeSubmit/(Mixed|Uniform)/4/' \
  --benchmark_repetitions=12 --benchmark_min_time=0.65s
"$bench" --benchmark_enable_random_interleaving=true --benchmark_report_aggregates_only=true \
  --benchmark_filter='^BM_(RemoteExecutor|RemoteWake|RuntimeWake/Batch)/' \
  --benchmark_repetitions=16 --benchmark_min_time=0.12s
```
