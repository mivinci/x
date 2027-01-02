# 并发快照测试中的线程生命周期

> 2027-01-02 已修复。测试用首份快照的编码回调协调四个写线程。

## 现象和复现

macOS arm64 上的 `FlightRecorderTest.ConcurrentWritersAndSnapshots` 在 TSan 下偶发中止。
导出线程在 [publish](../libx/x/trace/flight_file.c) 中检查 `lstat` 的 `errno`，
已经退出的写线程曾在 [record_at](../libx/x/base/trace.c) 中恢复同一地址的 `errno`。
[CI 日志](https://github.com/mivinci/x/actions/runs/53239302553/job/164870591900)

在旧用例的独立副本中，先创建快照请求线程，让它等主线程逐个 join 写线程后再提交
首份快照。用 relaxed 原子标志控制调度，在写入和编码回调中记录各自的 `&errno`。
本机复现了相同的两个栈，导出线程的地址与第一个已退出的写线程相同。

## 原因和修复

手动快照在第一次请求时启动导出线程。原用例允许写线程在导出线程启动前退出，
此时系统可以复用线程局部存储地址，测试也可能错过写入与导出的重叠。

[修复后的用例](../libx/x/trace/flight_recorder_test.cpp)先冻结空快照，等导出线程进入
编码回调后启动写线程。四个写线程各写入至少一条记录后才放行编码。首份快照应为空，
后续 19 份应有数据，逐份验证记录数和内容。所有线程汇合后检查快照数、完成回调次数，
以及记录数与丢弃数之和是否等于 2,000。

## 验证

macOS 的 TSan 通过 1,000 轮，ASan/UBSan 通过 200 轮。macOS 和 Linux 的 C++11
及 C++20 配置分别通过 100 轮。每个配置还跑过完整的 `xtrace_test`。

```sh
cmake --build build-tsan --target xtrace_test -j 4
ctest --test-dir build-tsan -R '^xtrace_test$' --output-on-failure --no-tests=error
TSAN_OPTIONS=halt_on_error=1:allocator_may_return_null=1 build-tsan/libx/x/trace/xtrace_test \
  --filter=FlightRecorderTest.ConcurrentWritersAndSnapshots --repeat=1000 --fail-fast
```
