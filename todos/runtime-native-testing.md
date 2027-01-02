# Runtime 原生测试框架

2027-01-02 已完成。libx、libxpp 和 xpp-check 的测试使用仓库自带的运行器。
CTest 继续选择可执行程序，运行器在程序内按 `Suite.Case` 选择用例。
用法、构建目标和命令行参数见[测试手册](../docs/libxpp/testing.md)。

## 接口与执行边界

- [默认入口](../libxpp/xpp/test.h)提供 `TEST`、`EXPECT`、`REQUIRE` 等短名。
  同一翻译单元已经有其他测试宏时，使用[带前缀的入口](../libxpp/xpp/test/prefixed.h)。
  [时钟控制器](../libxpp/xpp/test/runtime.h)可单独引入。
- [同步运行器](../libxpp/xpp/test/runner.h)只要求 C++11。每次重复重新构造夹具，
  按需创建独占临时目录。子进程重入具体用例和断言，核对退出状态与标准错误。
- [异步入口](../libxpp/xpp/test/async.h)支持 `async`、`workers(n)` 和 `paused`。
  同一签名接收 C++11 Promise 链与 C++20 协程。用 `xpp::test::tasks()` 提交
  随本例结束的子任务。用例级信号也能唤醒等待未读取 JoinSet 结果的父任务。
- 致命断言先保存原始诊断。Promise 用例返回失败，协程通过
  `REQUIRE(condition, co_await)` 交回控制权。内部终止信号穿过
  [into_result](../libxpp/xpp/promise/result.h)，普通取消仍可恢复。
  同步辅助函数只能退出当前调用，调用方可用 `ASSERT_NO_FATAL_FAILURE` 继续传播。
- [模拟控制器](../libxpp/xpp/test/simulation/check.h)记录失败种子、调度策略、
  决策日志和重放命令。关联[从 Flight Recorder 复现故障](trace-to-simulation.md)。

## 回归覆盖

- [同步框架自测](../libxpp/tests/framework.cpp)与[独立验证脚本](../libxpp/tests/check_framework.cmake)
  检查注册、重复名、零匹配、过滤、固定种子、失败后停止、诊断、退出码和清理。
- [异步自测](../libxpp/tests/framework_async.cpp)覆盖父子任务分别失败、独立清理作用域、
  虚拟时钟下的 7 ms 子任务、5 ms 期限、同刻完成、已就绪的竞争分支与模拟重放。
- [BT 客户端](../libxpp/xpp/bt/client_test.cpp)覆盖 TCP、四 worker 读取和订阅取消。
  [uTP](../libxpp/xpp/bt/utp_test.cpp)共用双端下载检查。[文件发布](../libxpp/xpp/bt/file_store_test.cpp)
  使用用例目录。[模拟断线](../libxpp/xpp/test/simulation/bt_test.cpp)由控制器驱动。
- [协议系统调用检查](../scripts/check-bt-io.sh)和[RTC 检查](../scripts/check-rtc-io.sh)
  用同一筛选表达式重复调度两次。CI 使用运行器的 HTTP/3 筛选参数。

迁移基线为 `58eabb5`。在 macOS arm64、C++20、OpenSSL、共享库、Fiber、tracing、
simulation、SQLite、QUIC、HTTP/3 和 WebTransport 配置下，逐项比对 235 个原有
测试程序的 4,524 个注册名称，包含全部参数和类型实例。新旧清单一致。
