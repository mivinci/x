# BitTorrent 的调度与 xpp Runtime

> 2027-01-02 已修复四项调度问题。会话继续由创建客户端的事件循环独占。

## 谁决定下一步工作

一个 `xpp::bt::Client` 对应一个 `xBtSession`。C 核心选择协议工作，C++ 驱动接入外部资源，
Runtime 决定哪个任务在何处运行。这个划分符合 Runtime 的线程归属和迁移约定。

| 层次 | 调度单位 | 当前行为 |
| --- | --- | --- |
| [C 核心](../libx/x/bt/job.c) | 种子、连接、块、作业 | `xBtPollJob` 根据宿主的可用类别领取工作。每次成功后将该种子移到队尾。多个种子共存时，每个种子的在途作业上限为全局上限的一半，向上取整。 |
| [C++ 驱动](../libxpp/xpp/bt/driver.h) | 一个会话 | 每轮处理到期事件、命令、作业完成、收发和结果，提交新作业并设置最近期限。网络和作业就绪时唤醒同一驱动。 |
| [Runtime](../libxpp/xpp/task/spawn.h) | 可运行任务 | `xpp::_::spawn_detached` 把驱动固定在创建客户端的事件循环。其他 worker 上的调用方可以迁移，通过邮箱、快照和唤醒器与驱动通信。 |

一次 `torrent.read_at()` 在首次轮询时投递需求。驱动用 `xBtReadAt` 取得读 ID，核心选择分片和对端。
收到块后，校验和存储作业的结果都回到所属循环提交。整片校验通过且写完后，驱动按读 ID
取走结果并唤醒调用方。取消读取只撤回该需求，其他读者可以继续使用同一分片。
见[读取](../libx/x/bt/read.c)和[提交](../libx/x/bt/storage.c)。

### 公平性和资源上限

- 在当前对端可提供的范围内优先满足最早的 `due_ns`。
  连续成功派发 8 个紧急请求后走一次后台路径，依次尝试已开分片、预读和稀缺优先。
  后台路径仍可能选中读者正在等待的片。停滞达到请求超时的一半后，允许另一对端补发一份。
  `due_ns` 是优先级提示，调用方用 `xpp::timeout` 控制等待上限。见[分片选择](../libx/x/bt/picker.c)。
- 发送按连接轮转，作业按种子轮转。活跃分片受全局字节数和
  单种子开片条件限制。一个种子拥有更多连接时可能得到更多发送机会。
  按种子分配字节和按预计排队时间选对端仍是设计目标。
  见[发送实现](../libx/x/bt/transport.c)和[原设计](../todos/bittorrent.md#协议和调度)。
- 默认 `max_jobs=64`，网络、校验、存储分别可占 32、4、28 个槽。小配置以 C 核心的
  全局上限为准。两个种子共用一个槽时，A 首次准备存储返回 `xErrno_Again`，B 立即获得该槽。
  A 在重试期限到达后再领取工作。见[作业额度](../libxpp/xpp/bt/job.h)。
- `xpp::bt::ClientBuilder::workers(n)` 配置每个客户端独立的校验池 `xpp::WorkPool`，
  默认按需启动至多 2 个线程。`xpp::bt::Client::add_torrent` 接收 `xpp::Bytes` 时，在投递命令前通过
  `xpp::work` 解析种子，默认与存储后端的阻塞操作及异步文件 I/O 共用工作池。
  `xpp::RuntimeBuilder::workers(n)` 配置事件循环，`xpp::RuntimeBuilder::blocking_threads(n)`
  配置 `xpp::spawn_blocking` 的线程池。资源核算要分别计入这些线程。
  见[客户端](../libxpp/xpp/bt/client.h)、[文件存储](../libxpp/xpp/bt/file_store.h)和
  [执行器](../docs/libxpp/promise/executor.md)。

## 复现和修复

以下调度实验使用 `xpp::test::Runtime` 暂停时钟、回环监听和可控存储。
时间均为虚拟时间。真实文件传输和跨线程的生命周期另用真实时钟或显式通知验证。

### 等待者占满控制命令额度

原先所有未结束的请求共享 1024 个名额，包括已经离开邮箱的请求。在没有对端的种子上，
1024 个 `torrent.finished()`、`torrent.metadata()` 或单字节读取都能单独让暂停和移除返回 `Busy`。

现在元数据和下载完成直接在种子记录上等待。检查条件与登记使用同一把锁，先记录第一次命中的结果，
再解锁唤醒。驱动分批通知等待者，在本次通知完成后才发布下一份快照。即使观察者所在的循环
在下载完成后一直停到移除结束，已登记的等待仍然取得成功，随后发起的等待取得 `Removed`。

读取和其他命令共用 FIFO，各有 1024 个名额。驱动按读 ID 查找结果。被拒绝的读取等
`ReadCapacity` 后重试，剩余字节足以接纳的较小请求仍可通过。实测同时挂起 1024 个完成等待和
1024 个读取后，仍可查询监听端口、暂停、恢复和移除。暂停使读取返回 `Paused`，移除使等待者
返回 `Removed`。另测 1024 个元数据等待跨暂停存活，关闭时全部收到 `Closed`。
见[命令准入和订阅](../libxpp/xpp/bt/state.h)及[驱动](../libxpp/xpp/bt/driver.h)。

### 后端拒绝会触发连续重试

让自定义的 `xpp::bt::Storage::prepare` 前 512 次同步返回 `xErrno_Again`，第 513 次成功。
原先驱动立即重新领取刚被拒绝的工作，经过多轮轮询完成了 513 次调用，时钟仍为 0 ms。
修复后，0 ms 时只调用一次，推进时钟后最终成功。后端自身可以等待容量时，直接挂起
`xpp::Promise`，10 ms 后完成的实验只调用一次。

没有容量信号的零副作用拒绝使用 `xBtDeferJob` 结算。全局就绪掩码只表达整个宿主的能力，
所以核心按种子和作业类型单独记录绝对期限，立即归还槽位。C++ 驱动从 1 ms 开始指数退避，
上限 64 ms。检查点和关闭存储的重试也使用会话定时器。短写后收到 `xErrno_Again` 或
`xpp::AsyncError::WorkPoolFull` 时，驱动上报存储错误，起始偏移只写入一次。
见[宿主契约](../docs/libx/bt.md#job-ownership)和[作业结算](../libx/x/bt/job.c)。

### 先入队的短读占满每轮预算

用 `xpp::all` 同时提交两个种子做存储复核。A 的首片长 32 KiB，前 32,767 次读取各立即
返回 1 字节，再返回 EOF。B 的读取立即返回 EOF。原先每轮都从头遍历，A 不断耗尽 128 次
协作预算，B 要等 256 轮。现在每个传输每次轮询最多完成 8 次短读写。实测 B 在 A 的
第 8 次读取后就得到执行，交换次序时 B 仍能先执行。

驱动记录当前阶段和已处理的最后一个 ID。每次取至多 32 条新命令，每组最多扫描 64 个条目，
每批最多领取 32 个作业，发送最多 64 次或累计达到 256 KiB。就绪项、读结果、事件与订阅通知
计入 Runtime 的协作预算。让出后从断点继续。通过 `xpp::_::WaitRelay` 记录扫描期间的真实唤醒，
即使它与主动让出合并，已扫过的就绪项也能在休眠前得到处理。用 80 条空闲连接触发首项自唤醒，
验证消费 EOF 和再次休眠。另用 192 个挂起的存储同时移除，释放后各关闭一次。
见[短读写](../libxpp/xpp/bt/job.h)和[唤醒转发](../libxpp/xpp/promise/relay.h)。

### 协议绝对期限被延后

用 `runtime.elapse(37)` 模拟从协议采样时间到设置定时器之间的耗时。没有额外唤醒时，
原先三条路径都把这段耗时加到了期限上。

| 实验 | 协议期限 | 修复前 | 修复后 |
| --- | ---: | ---: | ---: |
| 模拟 Tracker 返回 1 秒间隔，处理结果后推进时钟 | 1000 ms | 1037 ms | 1000 ms |
| 模拟 WebSocket 汇报挂起，创建作业后、首次轮询前推进时钟 | 20000 ms | 20037 ms | 20000 ms |
| uTP 向回环端口发送 SYN，在首包写入回报后推进时钟，接收端不应答 | 1000 ms | 1037 ms | 1000 ms |

原先驱动和 uTP 适配器用本轮开始时的时间计算相对延迟，网络作业在首次轮询挂起后才开始计时。
三条路径现已复用 Runtime 的绝对纳秒定时器。会话和 uTP 仅在最近期限改变时重新挂定时器。
网络作业先检查操作结果，恰好同时到期时已就绪的操作获胜。暂停后取消下次汇报。
见[网络作业](../libxpp/xpp/bt/job.h)、[uTP 适配器](../libxpp/xpp/bt/utp.h)和
[Runtime 绝对定时器](../libxpp/xpp/promise/adapter/timer.h)。

## 回归验证

在已配置的构建目录运行[原生调度测试](../libxpp/xpp/bt/scheduling_test.cpp)和
[C 会话测试](../libx/x/bt/session_test.cpp)。

```sh
cmake --build build --target xbt_test xbt_host_test bt_client_test bt_scheduling_test bt_utp_test -j 4
ctest --test-dir build -R '^(xbt_test|xbt_host_test|bt_client_test|bt_scheduling_test|bt_utp_test)$' --no-tests=error --output-on-failure
./build/libxpp/xpp/bt_scheduling_test --repeat=100 --fail-fast
./build/libx/x/bt/xbt_test --filter='BtSession.Deferred*' --repeat=100 --fail-fast
```

macOS 的 C++11 与 C++20 各重复 100 轮，ASan/UBSan 和 TSan 各重复 25 轮。
Linux GCC 两套构建分别重复 30 轮。另用已安装的 SDK 和本地 WSS Tracker
复测了[双进程 WebTorrent 传输](webtorrent-tracker-only.md)。

## 线程和退出

跨 worker 共享的索引、快照、游标和邮箱用短临界区保护，在挂起、运行后端或唤醒调用方前释放锁。
正常关闭驱动到 `Closed` 后销毁会话。强制退出时先结算已发布的通知，再终止其余等待。
工作线程持有独立的作业引用，校验池析构会等待在途工作返回。
见[工作池](../libxpp/xpp/task/work_pool.h)和[会话退出](../libxpp/xpp/bt/driver.h)。
