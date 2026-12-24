# 多个 worker 复用 xIOBlock 时的竞态

2026-12-23 已修复。涉及 [xIOBlock 的空闲链表](../libx/x/buf/io.c)。

## 现象和原因

两个 worker 在同一端口轮流接收 WebSocket 和 SSE 连接。TSan 报告一个线程在
`xIOBlockAcquire` 初始化 `refs`，另一个线程同时在 `pool_pop` 读取同一地址的
`head->next`。把负载简化为四个线程循环借还块后，旧实现第一轮就报告了
`xIOBlockRetain` 和 `pool_pop` 之间的竞争。

空闲块把引用计数的存储空间借给链表指针。原先的出栈先读表头，再读链接，
最后用 CAS 更新表头。另一个线程可以在前两次读取之间取走块，开始写引用计数。
即使后续 CAS 失败，读取链接也已发生。若块在这期间归还，相同地址还可能对应新的链接。

## 修复

共享块池按 32 条空闲链表分片，复用 [xSlabMt 的短临界区锁](../libx/x/base/spinlock_private.h)。
读取链接和摘除块在同一临界区内完成。每个线程只保存首选分片的编号，分片为空时会查找
其他分片。预热的块、其它线程归还的块和退出线程留下的块都能继续复用。

`xIOBlockPoolDrain` 逐片摘下链表，再在锁外释放。还有引用的块由持有方继续使用。
要在关停时清空整个块池，应当先结束所有使用者，再调用一次 drain。

## 复现和验证

在已启用 TSan 的构建目录中运行下面的测试。

```sh
cmake --build build-tsan --target xbuf_test xbase_test
TSAN_OPTIONS=halt_on_error=1 build-tsan/libx/x/buf/xbuf_test \
  --gtest_filter='xIOBuffer.*Block*' --gtest_repeat=300 --gtest_shuffle
TSAN_OPTIONS=halt_on_error=1 build-tsan/libx/x/base/xbase_test \
  --gtest_filter='*Slab*' --gtest_repeat=10
```

macOS arm64 上两组均通过。另以两个 worker 同时保持两条 WebSocket 和两条 SSE
连接，连续 1,500 轮验证各连接的消息、关闭、EOF 和端口重新绑定，TSan 未报告竞态。
