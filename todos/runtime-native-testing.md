# Runtime 原生测试框架

2027-01-01 待办，接口草案。目标是让 libx、libxpp 和 xpp-check 的仓库测试全部脱离
GoogleTest，保留 CTest 调度、现有构建开关和按组件运行的能力。
从 [BT 双端下载](../libxpp/xpp/bt/test_helper.h)和
[状态订阅取消](../libxpp/xpp/bt/client_test.cpp)开始试迁移。
首批用例能在未安装 GoogleTest 的环境编译、运行并准确报告失败后，再按目标扩展。

## 用例长什么样

下例展示拟议的 C++20 接口。第三个参数显式命名测试上下文。测试体返回
`xpp::Promise<void>`，框架在同步入口创建并驱动运行时。

```cpp
#include <xpp/bt.h>
#include <xpp/test.h>

XPP_TEST(Bt, ListenAndClose, t) {
  auto client = xpp::bt::Client::builder().build();
  XPP_REQUIRE(t, client);
  auto address = co_await client->listening();
  XPP_REQUIRE(t, address);
  XPP_EXPECT_NE(t, address->port(), 0);
  client->close();
  XPP_REQUIRE(t, co_await client->closed());
}
```

C++11 的同一入口接收普通 Promise 链。测试核心支持 `-fno-exceptions` 和关闭 fiber。
示例里的子任务即使释放 join handle，仍由本例的作用域负责等到结束。

```cpp
#include <xpp/promise.h>
#include <xpp/test.h>

XPP_TEST(Timer, CompletesChild, t) {
  t.tasks.spawn([] { return xpp::after(2); }).detach();
  return xpp::resolve();
}
```

## 执行边界

| 入口 | 执行者 | 适用范围 |
| --- | --- | --- |
| `XPP_TEST_SYNC` | 测试线程直接调用同步函数 | libx 的 C++ 测试、独立 Core、编解码、事件循环和调度器自身 |
| `XPP_TEST` | 每例一个调用线程驱动的 `xpp::Runtime` | 默认真实时钟，网络、文件、应用层异步调用 |
| `XPP_TEST_MT` | 每例一个显式指定 worker 数的 Runtime | 根任务固定，`t.tasks.spawn` 可迁移，`spawn_local` 固定在提交循环 |
| `XPP_TEST_PAUSED` | [虚拟时钟](../docs/libxpp/promise/timers.md#test-with-a-paused-clock) | 空闲时跳到下一期限，测试重试和计时顺序 |
| 同步控制器 | 测试线程持有 `xpp::test::Runtime` 或 [Simulation](../docs/libxpp/promise/simulation.md) | 分步推进时间、检查挂起点、断网、节点重启和重放 |

只在控制器里调用 `run_until_idle()`、`advance()`、`elapse()` 和 `sim.step()`。
真实套接字和磁盘回调用真实时钟。固定一个 worker 仍会启动独立线程，和调用线程驱动的
Runtime 分别验证。模拟功能受 `X_SIMULATION` 控制，失败报告保存种子、调度策略、
决策日志和可直接运行的重放命令。关联[从 Flight Recorder 复现故障](trace-to-simulation.md)。

## 生命周期和失败

1. 注册只保存稳定的套件名、用例名、定义位置、入口和选项。先过滤，再为选中的每个实例创建
   独立上下文、夹具和运行环境。每轮重复执行都重新创建。启动失败在该用例下报告。
2. 用 `block_on` 启动根任务，在 [`xpp::task::scope_for`](../libxpp/xpp/task/scope.h)
   里执行异步准备和测试体，期限覆盖所有已接纳的后代。上下文按值传递，
   `t.tasks` 复用 `xpp::task::Scope`。独立 `xpp::spawn` 建立独立根，测试辅助任务通过
   作用域提交。常驻服务用 `spawn_service` 或 `spawn_local_service`。
3. 普通子任务退出后停止服务，等到已登记的清理结束。夹具活到任务树收尾之后。
   准备部分失败也要释放已获得的资源。异步 teardown 在同一个 runtime 的独立清理作用域
   执行一次，然后关闭 runtime，最后发布结果。工作线程把诊断交给本例，报告器在测试线程运行。
4. 断言表达式只求值一次。失败时立即复制文件、行号、表达式、期望值、实际值和上下文，
   允许多个 worker 并发报告。`XPP_EXPECT_*` 记录后继续。协程中的 `XPP_REQUIRE`
   记录首因、请求中止当前测试树并 `co_return`。同步断言用普通 `return`；
   C++11 链在失败分支显式结束当前回调。作用域取消在调度边界生效。
5. `.into_result()` 在执行边界接收运行时错误。区分启动失败、断言、期限、运行时错误、
   用户异常和显式跳过。保留最先确定的失败及其位置，后续取消和清理错误作为附加诊断。
   协作式期限负责停止任务，CTest 的进程级超时处理阻塞回调或无法退出的清理。
6. 死亡测试和预期退出码测试在单独子进程重入指定用例，核对退出码、信号和输出。
   在启动 worker 前选择子进程模式。测试进程崩溃、重放分歧和断言失败分别报告。
7. 用例上下文按需创建独占临时目录。并行进程、参数实例和重复轮次各自隔离。
   任务和夹具退出后只清理本例成功创建的目录，清理失败附在原始结果下。
   [MkdirAndCleanup](../libx/x/fs/fs_test.cpp) 使用固定路径，同时运行两个构建时可能冲突。

## 独立运行器和构建

- 同步注册、断言、过滤和报告只要求 C++11。独立运行器提供一次 `main`。
  Runtime 适配按组件启用，避免给 xbase 测试和纯头文件消费者引入反向链接依赖。
  纯 C 宿主继续作为 CTest 可执行程序验证 C99 接口。
- 统一使用 `Suite.Case` 选择用例，支持列举、包含与排除过滤、重复、固定种子乱序、
  失败后停止和机器可读报告。重复名字和过滤后零匹配要有明确失败诊断。
  参数化和类型化测试为每个实例提供稳定名称。保留现有 CTest 目标、标签和标准要求。
- 迁移期间每个可执行程序只链接一个入口。已迁移的目标独立构建，未迁移目标由原有运行器
  执行。核对发现清单、参数实例、跳过原因和失败退出码，避免缺少依赖时默默减少覆盖。

## 实施与验收

- [ ] 建立同步运行器和自测。用子进程核对失败位置、退出状态、过滤及重复行为。
  严格 C++11 编译一个独立 Core 测试，检查链接依赖。让两个进程同时运行同名用例，
  在各自目录写入同名文件，确认任一进程先退出时另一份文件仍可读取。
- [ ] 接入 Runtime 和测试作用域。分别从父、子任务触发断言，让另一端等待 60 秒；
  验证及时退出、析构一次且保留首因。虚拟时钟下覆盖 7 ms 子任务成功、5 ms 期限取消、
  同一时刻完成与到期竞争。异常、fiber、tracing 开关分别验证，ASan 与 TSan 分开运行。
- [ ] 迁移 BT 的 TCP、uTP、文件发布、状态订阅和四 worker 读取。比较相同数据、断言和
  关闭次数。用[模拟断线测试](../libxpp/xpp/test/simulation/bt_test.cpp)验证控制器入口。
- [ ] 覆盖 fixture、参数化、类型化、跳过、异常和子进程测试。分批迁移 libxpp、libx、
  [xpp-check 的 runtime 用例](../tools/xpp-check/tests/runtime_test.cpp)及其构建目标。
- [ ] 更新 [BT](../scripts/check-bt-io.sh) 和 [RTC](../scripts/check-rtc-io.sh)
  系统调用检查、HTTP/3 过滤、CI 安装步骤、开发说明和 CMake 发现逻辑。最终在干净环境
  运行全量与最小组件构建，核对仓库测试、脚本、安装包和导出目标均已解除 GoogleTest 依赖。

## 待讨论

- 上下文显式命名和固定 `t` 两种写法，哪种更适合普通函数、协程和夹具共享实现？
- 多 worker、时钟和超时是否统一为一份用例配置，哪些模式值得提供专用入口？
- 首版独立运行器如何报告游离任务，如何区分受测库内部驱动和测试遗漏的后台工作？
