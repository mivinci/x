# MPSC 并发测试在生产者完成前退出

> 2027-01-02 已修复。消费者根据生产者完成信号和队列状态决定何时结束。

## 现象和复现

Linux arm64 的 C++11 全量测试中，`MpscTest.ConcurrentMultiProducerSingleConsumer`
在 4,000 个节点中只读到 3,000 个，缺少的值恰好是第四个生产者的 3,000 到 3,999。

用独立的测试副本让第四个生产者在第一次入队前等待。消费者取完前三批节点后，
在第 1,000,001 次空读时释放第四个生产者。等所有线程退出，再从队列取出剩余节点。
旧测试在这个调度下报告少了 1,000 个节点，主线程随后从队列中取到了这 1,000 个节点。

## 原因和修复

旧测试把连续空读的次数当作退出条件。生产者暂时得不到调度时，消费者可能先用完
重试次数。[并发用例](../libx/x/base/mpsc_test.cpp)现在在所有生产者完成后发布信号。
消费者空读时若尚未收到信号，就让出执行机会。收到信号后再取一次，覆盖最后一次
入队发生在空读和读取信号之间的情况。线程汇合后检查消费总数和队列是否为空。

## 验证

相同的延迟实验中，消费者取到全部 4,000 个节点，主线程复查时剩余 0 个。
在 Linux arm64 和 macOS arm64 上，三个并发用例在严格 C++11 和 C++20 下
各通过 100 轮。macOS 的 ASan/UBSan 和 TSan 配置各通过 25 轮。

```sh
cmake --build build --target xbase_test -j 4
build/libx/x/base/xbase_test \
  --filter='MpscTest.ConcurrentMultiProducerSingleConsumer:MpscTest.StressTest:MpscTest.SingleProducerSingleConsumer' \
  --repeat=100 --fail-fast
```
