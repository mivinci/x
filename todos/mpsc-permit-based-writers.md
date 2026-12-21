# TODO: bounded mpsc 满载时的写侧等待队列

> 来源：`issues/mpsc-single-slot-waiter-race.md` 修复（2026-08-24）的后续演进
> 状态：2026-12-21 已实现容量许可、统一 FIFO 与取消时的容量移交。满载队列继续使用 mutex，后续优化优先级低。

## 已实现

- bounded `Sender<T>::reserve()` 首次 poll 时申请容量，`try_reserve()` 立即返回。
  两者成功时返回可移动的 `SendPermit<T>`，关闭时返回 `ReserveError::Closed`。
  只有 `try_reserve()` 会返回 `ReserveError::Full`。
- `send()` 和 `reserve()` 共享一条侵入式 FIFO。环形缓冲区的原子计数包含
  排队标志，队首在唤醒前获得容量。取消排队直接摘链，获授后取消或丢弃许可
  会把容量交给下一位等待者。无竞争的发送、预留和接收快路径均无锁。
- 调用 `permit.send(value)` 时才确定写入位置。关闭会撤销尚未使用的许可，
  发送失败按 `try_send()` 的约定返回 `Closed` 和原值。已开始写入的消息
  仍参与排空。语义和示例见 [mpsc 手册](../docs/libxpp/channels/mpsc.md)。
- 通用 [Semaphore](../libxpp/xpp/sync/semaphore.h) 已支持固定容量和 FIFO。
  通道复用环形缓冲区的容量计数，以便在一次 CAS 中判断关闭、排队与剩余空间。

## 剩余工作

多核生产者持续写满同一通道时，登记、摘链和容量移交仍由同一把 mutex 串行化。
若实测该锁成为瓶颈，再评估无锁等待队列。比较时应同时记录吞吐、排队延迟、
取消成本和无竞争快路径开销。

## 非目标

- 不迁移 `AtomicPromiseWaker` 读侧（已无锁）
- 不实现 `add_permits(n)` 批量释放与 `recv_many`（按需再加）
- 不引入 loom 模型检查（以交错压力测试 + 状态机论证替代）

## 触发条件

- 多生产者满载基准或实际负载中，性能剖析显示等待队列的锁竞争占主要开销。

## 正确性要求

- per-waiter 状态机需覆盖：入队/出队/自取消与并发交付的竞态、close 批量唤醒、
  节点析构撤销登记（ABA）
- 回归覆盖全部 `MpscTest`、`MpscMtTest`、`MpscReserveTest` 和底层 `list` 测试，并运行 ASan 与 TSan。
