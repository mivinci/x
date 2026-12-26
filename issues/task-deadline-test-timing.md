# TaskTest 的 2 ms 截止时间偶发失败

> 2026-12-27 已修复。用暂停时钟分别验证排队和挂起两种状态。

## 现象

主分支的 `TaskTest.DeadlineCoversBodyAndDescendantsAndZeroSkipsFactory` 在
macOS OpenSSL C++20 上用时 24 ms。作用域按预期超时，但
`never.second.is_pending()` 仍为真。[CI 运行记录](https://github.com/mivinci/x/actions/runs/51897968049/job/160454487218)

## 原因

测试给整个作用域 2 ms，并假定子任务已经执行了
`return std::move(never.first)`。如果调度延迟耗尽这段时间，运行时会跳过子任务的首次
poll。此时外层仍持有 Promise，resolver 应当保持 pending。只有子任务取得 Promise
并挂起后，取消才会释放它。

## 验证

[截止时间测试](../libxpp/xpp/task/deadline_test.cpp) 用 `elapse(2)` 让排队中的子任务
过期，再单独用 `run_until_idle()` 确认子任务已挂起，分两次推进到 2 ms。两条路径
都检查 Promise 所有权和 resolver 状态。宽限期使用绝对纳秒截止时间，避免迟到的
回调把剩余时间向上取整。用法见[测试时钟](../docs/libxpp/promise/timers.md#test-with-a-paused-clock)。

```sh
cmake --build build --target task_deadline_test test_runtime_test
ctest --test-dir build -R '^(task_deadline_test|test_runtime_test)$' --output-on-failure
```
