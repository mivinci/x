# TODO: 共享调度器提交与唤醒的全局锁优化

> 来源：2026-12-25 在 Apple M4 Pro 上用 `BM_RuntimeScaling` 做 1 vs 4 worker 对照时发现
> 状态：未开始，等待按下面顺序实施并做前后对照

## 动机

`xSchedulerSubmit` 每次提交都无条件获取调度器全局锁 `s->lock`
（[scheduler.c:425](../libx/x/base/scheduler.c:425)）；外部线程提交还在同一临界区内完成
全局 MPSC 入队与 `notify_locked`（[scheduler.c:446](../libx/x/base/scheduler.c:446)）。
`notify_waiter` 每次跨线程唤醒也要获取同一把锁（[scheduler.c:261](../libx/x/base/scheduler.c:261)）。
[multithreaded-scheduler.md:356](multithreaded-scheduler.md#按同一-worker-的近期活动短暂自旋)
与 [multithreaded-scheduler.md:2021](multithreaded-scheduler.md#首版验收结果2026-12-23)
已把共用锁和批量唤醒列为待复核项。

当前基准（C++20 Release，5 轮中位数，固定总计算量 67,108,864 轮，有界在途窗口 64）：

| 单任务计算 | 生产者 | 1 worker 吞吐 | 4 workers 吞吐 | 加速比 | 有效核数 1→4 |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 2048 轮 | 1 | 247.9k/s | 677.4k/s | 2.73x | 1.47 → 4.39 |
| 2048 轮 | 4 | 243.3k/s | 530.7k/s | 2.18x | 1.50 → 5.56 |
| 8192 轮 | 1 | 69.9k/s | 279.7k/s | 4.00x | 1.23 → 4.35 |
| 131072 轮 | 1 | 4.99k/s | 19.66k/s | 3.94x | 1.02 → 4.04 |

`BM_RuntimeWake/Batch` 的 64 项批量唤醒从 1 worker 的 1.92M/s 降到 4 workers 的 1.09M/s
（0.57x）。提交越频繁、生产者越多，锁竞争越突出；任务加粗 4 倍后加速比即贴近 4x。

## 范围

1. **唤醒合并的原子快路径**：`notify_waiter` 先用原子状态判断已有 `notified` 或自旋者，
   若唤醒已在途中则直接返回，不获取 `s->lock`。优先缓解批量唤醒退化。
2. **外部分提交的锁分离**：把 `live` 链表登记、全局 MPSC 入队与唤醒决策拆开，
   常规提交路径用无锁 MPSC 加原子 waiter 检查，仅在停服或确实需要唤醒 sleeper 时取锁。

## 非目标

- 不调整自旋窗口（16 µs / 2 µs）、`STEAL_BATCH=16`、本地队列容量 256；已有对照实验，
  参数微调收益有限且容易互相牵制。
- 不改公开 API 或任务状态机语义，不引入 CPU 亲和性绑定。

## 触发条件

- 细粒度任务的高频外部提交、多生产者提交或批量唤醒成为实测瓶颈，且性能剖析显示
  `s->lock` 争用占主要开销。

## 正确性与验收

- 覆盖停服与并发提交、取消与 `abort`、worker `detach`、最后一份任务清理，杜绝丢唤醒和重复清理。
- 前后对照 `BM_RuntimeScaling` 与 `BM_RuntimeWake/Batch`，同时复测固定 Executor 竞争和定时器偏差。
- `scheduler_test`、`xbase_test` 全量通过，macOS 与 Linux 的 C++11、C++20、ASan、TSan 均通过。
