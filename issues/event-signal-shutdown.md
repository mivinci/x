# HTTP 服务收到 SIGTERM 后偶发被信号终止

2026-12-30 已修复。关联[服务生命周期](../todos/service-lifecycle.md)。

## 现象与原因

在 macOS 启动 [HTTP 压测服务](../libxpp/bench/http/echo_server.cpp)，使用一个 worker，
等服务报告就绪，依次核对三次 `GET /ping`，再向该进程发送一次 SIGINT 或 SIGTERM。
两组旧版本各有 5 次 SIGTERM 直接终止进程，每组共发送 250 次 SIGTERM。

kqueue 的 `EVFILT_SIGNAL` 可以早于目标线程进入信号处理函数。循环收到通知后开始关停，
撤销监听并恢复默认处理方式，仍在等待送达的 SIGTERM 随后会终止进程。
现在由[信号处理函数](../libx/x/base/event_signal.c)写入订阅的非阻塞管道，
所属循环在可读时执行回调。最后一个订阅撤销时恢复先前的处理方式。

## 复现与验证

在 macOS 的 kqueue 构建中运行以下回归。子进程先阻塞 SIGTERM 并触发它，检查信号
仍在等待送达时回调次数为零，再解除阻塞并驱动循环，检查回调恰好执行一次。

```sh
cmake --build build --target xbase_test signal_test -j 4
./build/libx/x/base/xbase_test --gtest_filter='EventSignal*:*Signal*'
./build/libxpp/xpp/signal_test
```

修复后使用端口零和一个 worker 逐次启动独立进程。交替发送两种信号各 250 次，
1,500 次请求都返回 200 和 `pong`。500 个进程的退出码均为零，每次退出后均可在
原地址重新监听。另见[订阅撤销测试](../libx/x/base/event_signal_test.cpp)与
[跨线程关闭测试](../libxpp/xpp/signal_test.cpp)。

## poll 唤醒管道的回收

检查退出流程时还发现，使用 poll 的循环通过 `pipe` 创建唤醒管道，只设置了非阻塞
标志。缺少描述符批量关闭扩展时，执行新程序可能把唤醒管道一起带入子进程。
现在唤醒、信号与命令管道共用[管道创建函数](../libx/x/base/pipe_private.h)，
两端都设置 `O_NONBLOCK` 和 `FD_CLOEXEC`。Linux 优先使用 `pipe2` 在创建时设置。

```sh
cmake -S . -B build-poll -G Ninja -DX_COMPONENTS=runtime -DX_BUILD_TESTS=ON \
  -DHAS_SYS_EVENT_H=OFF -DHAS_SYS_EPOLL_H=OFF
cmake --build build-poll --target xbase_test -j 4
./build-poll/libx/x/base/xbase_test --gtest_filter=EventRunRegression.WakeDescriptorsAreNonblockingAndCloseOnExec
```

macOS 强制选择 poll 时，修复前两个 `FD_CLOEXEC` 断言均失败，修复后通过。
Linux ARM64 的 poll 配置额外禁用 `X_HAS_SPAWN_CLOSEFROM_NP`，同一回归和
原有的进程命令测试均通过。
