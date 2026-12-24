# Issue: Command.NonZeroExitCode 偶发失败 —— 子进程立即退出路径的 flaky 测试

> 2026-12-23 已复现并修复 POSIX 快速退出路径。首次调查记录保留在下文。
> 首次观测：PR #82 的 Symbol visibility lane（2026-08-25，run 2）——`sh -c "exit 42"` 的完成回调 10s 内未触发（`ctx.done == 0`、`exit_code == 0`）

## 现象

`libx/x/base/command_test.cpp` 的 `Command.NonZeroExitCode`（及同类立即退出命令测试）在 CI 上偶发失败：

```
command_test.cpp:188: Failure
Expected equality: ctx.done (0) vs 1
command_test.cpp:189: Failure
Expected equality: ctx.result.exit_code (0) vs 42
```

done 回调在测试的 10 秒等待窗口内从未触发。

## 早期复现尝试

- Linux 容器（Debian trixie、shared 构建、当前分支含 inflight/offload 修复）：`--gtest_filter='Command.NonZeroExitCode'` 循环 **30 次零失败**
- macOS ASan 全量：多次通过

未复现 → 判定为**加载敏感的时序 flake**（GitHub runner 高负载时）。与 PR #82 的改动
（含 inflight 重设计）无关——command 路径不使用 offload/task。

## 早期排查方向

`command_posix.c` 的"子进程在事件源注册前退出"竞态处理（:645-659 的 waitpid probe，
注释明言 "Register the event source BEFORE the waitpid probe below. Do a
non-blocking waitpid to catch this race"）。高负载下该窗口可能变宽：

1. 事件源注册与 waitpid probe 之间的通知丢失路径
2. done 队列投递后的唤醒在重负载下被延迟超过 10s（epoll 唤醒丢失/饥饿）
3. 信号驱动（SIGCHLD）路径的信号合并导致的丢通知

## 复现/验证

```bash
# 高并发压力（本地 Linux 容器）
for i in $(seq 1 100); do ./build-export/libx/x/base/xbase_test \
  --gtest_filter='Command.NonZeroExitCode' 2>&1 | grep -q Failure && echo "FAIL at $i"; done
# CI 失败日志：PR #82 run 32801039556 / job 97661741007（Symbol visibility lane）
```

## 2026-12-23 复现和修复

用 `3a2cb79` 的旧程序换库时，`Command.DiscardAll` 也出现了十秒内收不到完成
回调的现象。独立程序在调用 `xCommandExecutorSubmit` 前用 `pthread_atfork` 安装
父进程钩子。在钩子里用 `waitid(P_ALL, 0, &info, WEXITED | WNOWAIT)` 确认唯一的
子进程已执行 `exit 42`，保留退出状态给执行器收取。这可以稳定复现两种错误。

- 普通管道在提交时用 `waitpid(WNOHANG)` 收走了退出状态。随后信号处理跳过
  已退出的子进程。若两路输出都丢弃，后续也没有读事件触发完成检查。
- 伪终端可能在提交返回前交付结果，随后提交代码又把已完成的执行器标为运行中。

多循环下，原来的进程级链表还会把其他循环的子进程交给首个循环处理。尝试在循环间
转交进程级信号监听时，macOS 上用两个线程反复竞争注册和撤销，30 个独立进程中
有 17 个被 `SIGCHLD` 终止。

[POSIX 执行器](../libx/x/base/command_posix.c) 现在由每个子进程的所属循环独立
收取退出状态。[kqueue](../libx/x/base/event_kqueue.c) 用 `EVFILT_PROC` 监听
`NOTE_EXIT`，Linux 用可读的 pidfd。若注册赶不上子进程退出，或系统缺少原生监听，
下一次循环就用 `waitpid(WNOHANG)` 检查，仍在运行时每 10 ms 复查。退出监听本身
维持循环活性。执行器确认退出且输出完全排空后，先撤销监听、定时器和文件描述符，
再进入空闲态并交付结果，允许回调直接销毁执行器。

[回归测试](../libx/x/base/command_test.cpp) 包含 `EarlyExitsSurviveDestroyInCompletion`
和 `IndependentLoopsCollectOnlyTheirOwnChildren`。在包含这两个用例的六项回归中，
macOS C++11、C++20、ASan、TSan 各重复 100 轮，2,400 次全部通过。两个线程同时提交
普通管道和伪终端命令，macOS 34 次独立运行共 8,704 个子进程，Linux arm64 ASan
一次运行共 256 个子进程，均在各自循环收到一次退出码 42。禁用原生监听的
macOS 构建另通过全部 29 个命令用例。
