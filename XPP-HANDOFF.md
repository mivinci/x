# xpp 调度器与 HTTP 服务交接 · 2026-12-20

> 最新结果见 [HTTP 流式收发](#http-流式收发)。上一阶段见 [HTTP 尾延迟优化](#http-尾延迟优化)、[HTTP 服务验收](#http-服务验收) 和 [Promise、调度器及 Executor 验收](#最终验收记录)。下文按时间保留历次检查点。

在 /Users/leo/Workspace/mivinci/xpp 原目录继续。先读 AGENTS.md，运行 `git status --short --branch`，以最新验收记录为准。

## 工作区与用户约定

- 沿用 main，交接时 HEAD 为 3af6742。用户明确要求直接在当前目录工作，禁用额外 worktree。libdlproxy/ 是用户有意删除的，构建配置已相应调整，请保留删除。
- 交接前有 177 个已跟踪文件发生变化，另有 12 个未跟踪文件，包括 scheduler.h、executor.h、测试、C 源文件和手册。保留全部现场，单看 git diff 会漏掉新增文件。交接文件仅供本地续接。
- 用户偏好由主代理负责困难设计和最终复核。简单且独立的任务可并行交给 tokencake 的 DeepSeek，主代理需亲自检查改动和验证结果。

## 第一件事：修复 TCP 监听器生命周期

新增回归在 libx/x/net/tcp_test.cpp:218。accept 回调关闭并释放 listener 后，listener_on_event 继续下一轮，在 libx/x/net/tcp_listener.c:164 读取 l->listen_fd。旧 ASan 日志为 /private/tmp/xpp-final.nR2u02bi/accept-pre.log。中断时已复现，修复和复测待完成。

在仓库根目录运行，修复前后都用同一条测试命令，改动后先重建。

~~~sh
cmake --build build-asan --target xnet_test -j 4
./build-asan/libx/x/net/xnet_test --gtest_filter=TcpTest.AcceptCallbackCanCloseTheListener
~~~

检查回调返回时对象的所有权及关闭顺序，确保关闭后停止访问 listener，正常监听时仍能在边沿触发模式下排空待接连接。复核 TLS 待握手连接的清理，再跑整个 TcpTest 套件。

## 原始目标与已确认的设计

1. 修正单线程 Promise/fiber 互唤醒丢栈、park 忙等、spawn 完成态泄漏、WorkAdapter 悬垂句柄、discard() 和 C++11 兼容性问题，逐项验证。
2. 单线程和多线程共用每个 loop 的就绪队列。Executor 绑定一个 loop，Runtime 管理多个独立线程与 loop。任务由归属线程轮询、恢复和销毁。验收跨线程提交、唤醒、join、取消和关停，补齐测试与手册。
3. 用户确认保留 .await() 并从设计上防误用。同步入口和 fiber 可用。普通 spawn、事件回调、线程池工作回调等禁止同步等待的上下文应在首次 poll 前抛 BlockingAwaitError，覆盖立即就绪和挂起两种情况，被拒绝的 Promise 仍可在合法上下文等待。C++11 用返回 Promise 或 .then()，C++20 可用 co_await。

## 已落地的工作与核对入口

- 调度与任务：从 libxpp/xpp/{scheduler,executor,spawn,promise_waker}.h、executor_test.cpp、promise_sched_test.cpp、promise_deadlock_test.cpp 和 docs/libxpp/promise/{executor,await}.md 入手。核对 fiber 恢复、休眠唤醒、任务释放和 owner 退出时待处理任务的行为。
- C 事件循环与适配器：libx/x/base/ 的事件循环、task、定时器和线程池生命周期已调整。关停期间拒绝重新提交工作，退出嵌套作用域恢复外层循环。查看 event_timer_handle_test.cpp、event_work_lifecycle_test.cpp 和 libxpp/xpp/promise_adapter_work_lifecycle_test.cpp。
- 异步 I/O 与网络：已调整 AsyncFd 就绪后重试、读槽位、跨 loop 检查、UDP 绑定、TCP 传输层、主机名校验及 TLS 上下文寿命。旧会话记录显示 OpenSSL 和 mbedTLS 本地证书正反例通过。另有通道、文件系统、DNS、文档、构建和 CI 改动，收尾时按实际 diff 复核。

## 验收顺序

旧日志目录 /private/tmp/xpp-final.nR2u02bi/ 可能随系统清理。tls1-*-latest-ct.log 显示默认、C++11、ASan、TSan、poll、关闭 fiber、mbedTLS 七个配置当时均通过 io_async_fd_test、net_tcp_test、net_udp_test、net_tls_test 四项。以上结果早于新增的 C 监听器回归。最终全量验收仍待完成。

~~~sh
./build-asan/libx/x/net/xnet_test --gtest_filter='TcpTest.*'
cmake --build build -j 4
ctest --test-dir build --output-on-failure
cmake --build build-asan -j 4
ctest --test-dir build-asan -L xpp --output-on-failure
cmake --build build-tsan -j 4
ctest --test-dir build-tsan -L xpp --output-on-failure
cmake --build build-cxx11 -j 4
ctest --test-dir build-cxx11 -L xpp --output-on-failure
git diff --check
~~~

- ASan 和 TSan 使用独立目录。额外构建目录在旧日志目录下的 poll、nofiber、mbed，先核对 CMakeCache.txt，再重建并复测受影响用例。TSan 的既有问题见 issues/tsan-preexisting-races.md。
- 本机 GoogleTest 可能将 C++11 测试的实际标准提升到 C++17。另用严格 -std=c++11 独立编译公开头和适用示例。核对上一会话末尾返回的 I/O、通道、Promise、Executor 文档示例验证结果，缺失的重新运行。
- 按 AGENTS.md 检查格式、clang-tidy 和文档构建，覆盖新增文件。最后按原目标汇报通过项、失败项与未验证项。

原会话：[查看 dsh 会话上下文和当前目标](t3-thread://v2/f1f720af-cc60-4252-b9f2-c9b4ba0001f8/881d062e-9045-406c-b87d-563f9347183d)


## 2026-12-20 恢复检查点

- 已从 `XPP-HANDOFF.md` 与本线程检查点恢复，所有既有修改、未跟踪文件与 `libdlproxy/` 删除均保留；未创建 worktree、未提交。
- Arena 内联移动/已移动对象防御、Promise 分配器溢出与 Arena 回退、空 Promise 统一 `std::logic_error`、PromiseWaker 和 JoinHandle 防护已修复并复核；本轮 ASan 回归通过（arena 29、promise 49、coroutine 23、executor 28、IO/channel 相关全套）。
- 基准对比扫描已完成 `before/after` 8 轮，时间、延迟、分配统计在 `/private/tmp/xpp-runtime.TGNZ1Ey8/final`。最后汇总的 `RemoteExecutor` 两次分配计数存在 1 次/152B 跨线程边界抖动，已改为数值容差校验；最终数值需以重跑汇总为准。
- 两个只读文档核验子任务（Promise/IO/Channels/HTTP/Timer/Event/FS/Net 与其余 libxpp 手册）仍在运行；已确认 `result.md` 的 `map + and_then` 示例注释与条件不符，待修正并重新提取验证。
- 尚待完成：最终修改后的 release 基准重跑与量化摘要、macOS 8 配置与 Linux QEMU 6 配置全矩阵、公开头/C++11/C++20 strict/format/tidy/共享导出检查、当前手册全量复核与文档构建。

## 2026-12-20 10:06 检查点

- Router 中间件生命周期实现与多中间件回归已复核：`Dispatch` 以 `Arc<HandlerFn>` 和 `OwnPromiseNode` 保活；ASan `http_router_test` 23/23 通过。
- `Vec` 的类型化重定位、复制/移动、`retain`、`swap_remove` 与分配失败路径已实现；ASan `vec_test` 61/61、`arena_test` 26/26 通过。`arena_move_probe` 与 `route_grow` 已输出预期结果。
- 文档 `vec.md` / `allocator.md` / `arena.md` 已更新，但仍需收紧：`vec.md` 的异常安全表述应区分强保证与“原容器有效、内容可能为有效未指定状态”，并补充 `Alloc` 必须 nothrow move constructible/assignable 的约束；`arena.md` 的移动构造伪代码应与真实 `arena.h` 对齐。
- 注意到 `promise_allocator.h` 尚未纳入当前检查点前的重建。`promise_test` 的旧产物通过，但需重建 ASan 后复核异常构造和新 Arena 分配失败时的释放路径；组合命令中 `allocator_test` 的超大分配用例因未设 `ASAN_OPTIONS=allocator_may_return_null=1` 而中止，非产品回归。
- 所有最终矩阵与文档构建在 `Vec` 改动后均需重跑（macOS：`asan tsan cxx11 shared nofiber poll mbed default`；Linux QEMU：`poll asan tsan clangtsan mbed plain headers`），并重跑 `verify_compiler.py headers/strict/format/tidy`、共享导出检查与 `verify_docs.py`。
- 当前无运行中的测试进程，无 worktree，未提交；工作区现有全部修改与未跟踪文件保留。

## 最终验收记录

2026-12-20，上海时间。沿用 `main`，HEAD 为 `3af6742`。工作区保留 236 个修改、20 个原有删除和 15 个未跟踪文件，包括本记录。`libdlproxy/` 的删除出自用户要求。全部测试已退出，改动留在当前工作区。历史检查点的未完成项以本节为准。

### 异步接口与调度

- 公共操作返回一个单消费者 `Promise<T>`。C++11 的 `.then()` 消耗输入并惰性执行回调，返回的子 Promise 展平一层。C++20 协程在首次轮询进入函数体。对照启动时机时，把同一份操作结果按值传入两种实现。在协程体内调用立即启动的工厂会把该调用推迟到首次轮询。
- 两种写法都走 `PromiseNode::poll(cx)`。`Result` 的错误分支是普通值。异常沿链传播，并可在 `co_await` 处捕获。`Promise<void>` 的回调无参数，`Promise<xpp::Void>` 的回调接收一个值。组合节点内嵌生产者，先销毁子节点和协程帧再释放闭包。
- 同步入口和独立 `xpp::fiber()` 可以 `.await()`。普通任务、事件回调、延续函数、协程及线程池工作函数在首次轮询前收到 `BlockingAwaitError`，命名的有效 Promise 可在合法上下文重试。等待中发现当前线程绑定了另一个 loop 时保留已有进度。`yield()` 返回立即就绪的单位值。
- 每个 loop 按需安装一份调度状态。`Executor` 绑定一个 loop，`Runtime` 轮流选取工作线程。已接收任务的轮询、恢复和销毁始终归原线程。普通链随所有者释放，丢弃独立任务结果会分离任务。`join()` 取一次结果，`abort()` 请求协作取消。Runtime 工作线程调用 `shutdown()` 时请求停止，外部调用者等待各线程退出。
- 单线程入队跳过跨线程互斥锁。两种模式共用原子引用和 MPSC 队列，支持来自其他线程的完成通知。唤醒句柄按需创建，重复通知合并。`X_RUN_WAIT` 最多连续 16 次直接执行单个就绪任务，随后处理完整的回调、I/O 和定时器批次。等待独立生产者且 loop 空闲时，休眠前最多检查通知 256 次。无 loop 的线程用条件变量等待。
- 复核入口见 [Promise 手册](docs/libxpp/promise/README.md)、[任务与取消](docs/libxpp/promise/executor.md)、[调度细节](docs/libxpp/promise/internals.md) 和[交互架构图](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted-architecture.html)。

### 已复核的回归

- 修复 accept 回调关闭监听器后的访问、TLS 待握手连接收尾、定时器和线程池工作项的取消及回收。覆盖 fiber 相互唤醒和嵌套恢复、关闭期间销毁待处理任务、空 Promise、重复通知、结果丢弃及工作槽位复用。
- `Vec` 用对象构造与析构处理非平凡类型的重定位，覆盖扩容时自引用及异常回滚。`Arena` 移动和 Promise 分配器回退、对齐与构造失败路径已纳入最新构建。`Router::Dispatch` 保持实际调用的处理器存活，子操作先释放。根路由、merge、nest 共 18 层中间件，4 种配置合计 160 个本机请求，顺序、响应和捕获释放均通过。
- HTTP 服务端把中间件工厂、同步处理器、延迟回调和挂起后协程抛出的异常转为 500，后续正常请求成功。独立调用 Router 时由调用方处理异常。沿用既有生命周期，`serve()` 调用时开始监听，`stop()` 完成停止通知，销毁 Server 关闭监听器和连接。见 [HTTP 服务端手册](docs/libxpp/http/server.md)。

### 正确性与手册

| 环境 | 覆盖 | 结果 |
| --- | --- | --- |
| macOS ARM64，Apple Clang 21 | 默认、ASan、TSan、C++11、共享库、关闭 fiber、poll、mbedTLS | 8 个配置，677/677 CTest |
| 本机 QEMU，Debian ARM64 | epoll、poll、ASan 含泄漏检查、GCC 和 Clang 两种 TSan、mbedTLS、共享库 | 7 个配置，609/609 CTest |
| 兼容性 | 各平台独立头文件编译 310 项和跨标准混编 8 项。另有 macOS 严格 C++11 50 项和 C++20 7 项，Linux 严格 C++11 36 项和跨标准契约 16 项 | 全部通过 |
| 专项 | 14,400 次任务结果、异常、取消与归属线程释放。6 项并发关停与 2 项 HTTP 回归各重复 20 轮。TCP 监听器等 11 项 | 全部通过 |
| 导出 | 每个平台 10 个共享库，按仓库规则核对项目导出函数。Linux 客体的 sh 以 here-doc 提供符号列表，另用动态符号表交叉核对 | 两端相同的 587 个名称全部在允许列表 |
| 静态检查 | 151 个涉及改动的源文件通过 clang-format 18。clang-tidy 检查 libx 76 和 libxpp 77 个测试翻译单元 | 项目警告和错误均为 0，`git diff --check` 通过 |

1,286 是各配置的 CTest 项累计数。macOS 的 poll 后端缺少外部可轮询描述符，跳过 `ExecutorTest.LocalSubmissionSignalsExternalPoller`，kqueue 已执行通过。Linux 另做的缺少 Python 情形按预期跳过依赖 Python 的用例。Windows 及原生 Linux x86-64 未实测。libx 另有 17 个与 HEAD 相同的文件存在格式差异。

手册的 66 个 libxpp 页面及 3 份 README 共 338 个 C++ 代码块，其中 303 个运行、35 个仅编译，片段补齐最小上下文。事件循环、任务和 fiber 三章另有 20 个 C99 程序在两平台运行通过，1 个私有结构摘录仅编译。mdBook 的 122 章、94 张 Mermaid 图及 1,921 处锚点引用全部通过，内部断链为 0。Doxygen 现按真实函数名生成接口，核对了宏声明的 566 个 C 函数及返回类型和锚点，还检查了 C++ 的 fiber、co_await、then、Executor、Runtime、join、serve 和 stop。生成过程有 139 条 C 和 48 条 C++ 警告，涉及注释分组、模板递归及注释标签，错误为 0。mdbook-mermaid 对 mdBook 版本给出提示。

### 性能结果

Apple M4、Apple Clang 21、C++20 Release。基线取自本轮优化前保存的调度相关头文件，两个版本使用相同基准源码和当前 Release xbase。8 轮交替计时取中位数。跨线程延迟每项每版 18 万次，从 resolve 到恢复执行。提交往返计入取回结果。两轮分配统计每项各 1 万次，计数范围为 C++ `new` 和 `new[]`。远端基线的两次计数相差 1 次分配。环境未固定 CPU 亲和性。

| 操作 | 基线 | 当前 |
| --- | ---: | ---: |
| 立即就绪的 .then() 组合 | 53.18 ns | 49.77 ns |
| 立即就绪的 co_await 组合 | 76.39 ns | 76.18 ns |
| 本地 spawn 往返 | 216.06 ns | 175.72 ns |
| 本地 Executor 往返 | 213.34 ns | 173.52 ns |
| 每批 64 个 spawn，折算单项 | 113.56 ns | 96.39 ns |
| 独立 fiber 启动并取回结果 | 5.044 µs | 5.063 µs |
| 跨线程 .then() 唤醒 p50 / p99 | 2.000 / 3.500 µs | 1.375 / 3.250 µs |
| 跨线程 co_await 唤醒 p50 / p99 | 2.625 / 3.750 µs | 1.417 / 3.333 µs |
| 远端 Executor 往返 p50 / p99 | 4.500 / 6.875 µs | 2.042 / 5.792 µs |
| 本地 spawn 或 Executor 分配 | 7 次，776 B | 6 次，512 B |
| lazy 分配 | 2 次，296 B | 1 次，32 B |

主要收益来自调度与跨线程通知。就绪协程组合和独立 fiber 启动的差异落在轮次波动范围内。另用严格 C++11、C++20 和 fiber 开关做 8 轮交错测量。以动态输入组合两个就绪值时，C++11 的 .then() 为 56.86 至 57.57 ns，C++20 的 co_await 为 77.31 至 77.94 ns，区间两端分别对应关闭和开启 fiber。

临时产物会随系统清理。可从[验收汇总](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted-summary.log)、[手册示例](/private/tmp/xpp-runtime.TGNZ1Ey8/verified-manual.log)、[构建与链接检查](/private/tmp/xpp-runtime.TGNZ1Ey8/verified-book-final.log)、[API 签名](/private/tmp/xpp-runtime.TGNZ1Ey8/api-signatures.log)、[交互基准结果](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted-performance.html)、[全部计时](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted/times.csv)、[延迟分布](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted/latencies.csv)、[分配统计](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted/allocations.csv)和[严格标准对照](/private/tmp/xpp-runtime.TGNZ1Ey8/accepted/standard-cost-medians.csv)复核。

## 2026-12-20 13:15 HTTP 服务验收检查点

- 新增 `http::serve(TcpListener, Router[, shutdown])`、监听器移交与优雅关停。已区分读端提前释放和请求体队列满，提前回复后复用连接的回归通过 40 轮。双线程文件服务通过 8 组，C++ 手册 341 个代码块已验证。
- 核对 `/private/tmp/xpp-http.ymI5Afd4/` 的日志与进程，macOS 默认、ASan 和 Linux ARM64 ASan、mbedTLS、poll、plain 已各通过 88 项。两端 TSan 分别在 allocator_test 和 xbase_test 开始时中断，进程均已退出。
- 续跑两端 TSan 和剩余配置，补测早于请求体修复的 macOS 默认、ASan 与 Linux ASan、mbedTLS。待完成 C 手册运行、文档构建、头文件和导出复核、静态检查及最终版 HTTP 性能测量。上节为 Promise 阶段的记录。

## 2026-12-20 13:42 HTTP 关停复核

- HTTP/1.1 在排空时继续读取提前响应后的上传。HTTP/2 在正常结束时保留上传完成回调，流取消时撤销待派发的通知。另加了请求体队列满时返回 413 的回归。15 个相关用例在 ASan 下各通过 40 轮。双线程文件服务 8 个配置复测通过。
- `/private/tmp/xpp-http.ymI5Afd4/accepted-source.json` 记录了本次验收所用的 502 个源码及构建文件。macOS 的 `accepted-{poll,mbed,default,asan}.log` 和 Linux 的 `linux/accepted-{asan,mbed,tsan,clangtsan}.log` 各通过 88 项。macOS 初次 TSan 的分配失败测试需使用仓库脚本的 `allocator_may_return_null=1`，已补入临时驱动。
- `mac-recheck.log` 和 `linux/accepted.log` 正在记录后续配置。等 Linux 矩阵退出后运行 `linux/doc-http-check.py`。两端完成后运行 `check.py source code docs guestdocs mac linux exports`，再用 `perf.py` 测量。保留 `before` 的阶段起点二进制。

## HTTP 服务验收

2026-12-20，当前 `main` 的 HEAD 为 `3af6742`。项目目录沿用原工作区。原先的 271 条工作区状态记录均在，包括 `libdlproxy/` 下 20 个有意删除。新增的 `libxpp/xpp/http/serve_test.cpp` 也是交付内容。上一个 Promise 阶段已验收，用户已清除对应的长期目标。

### 接口与生命周期

- `net::TcpListener::bind` 绑定 IPv4 明文监听器后暂停接收，内核保留等待连接。`accept()` 只占用一个等待位置。移交给 HTTP 前需保持监听器空闲。`into_raw() &&` 仅在所属事件循环上成功，失败时原对象保留所有权。
- `http::serve(std::move(listener), std::move(app))` 返回 `Promise<http::Result<void>>`。调用时接管参数，首次轮询才开始分发。C++11 返回 Promise 或组合 `.then()`，C++20 用 `co_await`。服务及请求处理器在所属事件循环执行，独立操作可提交到另一个 Executor 并通过 `join()` 取回结果。
- 第三个参数可传 `Promise<void>`。信号就绪后释放监听端口，HTTP/1.1 禁止复用，HTTP/2 发出 GOAWAY，排空在途请求和缓冲写后返回。直接丢弃服务、输掉 `race` 或终止所属任务走取消路径。`spawn` 后丢弃结果会让任务独立运行。保留 `JoinHandle` 可以调用 `abort()`。
- `Server::builder()` 保留显式句柄和空闲超时配置。`server.serve()` 立即启动，`stop()` 只结算通知，句柄析构关闭连接。所属事件循环先关闭时，待处理的通知以 `TaskCancelled` 结束。
- C 层用 `xTcpListenerSetCallback` 切换接收回调。`xHttpServerListenOn` 成功时接管监听器，包括 TLS 监听器已开始的握手。`xHttpServerShutdown` 在最后一条 HTTP 连接关闭后通知。提前回复的正常上传仍按 `on_done`、`on_close` 的顺序结束。中断或拒收时由 `on_close` 清理。WebSocket 升级后的连接由独立的关闭流程或服务析构处理。
- C 上下文持有 `Upload`，处理器共享 `ReqState`，通过 `on_close` 释放请求状态。读端被放弃时消耗剩余上传以支持复用。读端仍在且已有 256 个块排队时，再来一块会触发 413。Router 通过 `Dispatch` 让被调用的闭包活到子操作释放，`Vec` 对非平凡对象逐项构造和迁移。

相关实现与示例见 [C++ HTTP 手册](docs/libxpp/http/server.md)、[C HTTP 手册](docs/libx/http/server.md)、[端到端用例](libxpp/xpp/http/serve_test.cpp)和[基准程序](libxpp/bench/http/echo_server.cpp)。

### 功能与文档

本阶段临时目录为 `/private/tmp/xpp-http.ymI5Afd4/`。在仓库根目录执行 `python3 /private/tmp/xpp-http.ymI5Afd4/check.py source code docs guestdocs mac linux exports` 可复核[验收汇总](/private/tmp/xpp-http.ymI5Afd4/accepted-summary.log)。[文件清单](/private/tmp/xpp-http.ymI5Afd4/accepted-source.json)记录了 502 个源码、构建及导出文件的 SHA-256。下表的 CTest 数字按配置累计。

| 平台 | 配置 | 通过 |
| --- | --- | ---: |
| macOS ARM64 | 默认、ASan、TSan、共享库、poll、mbedTLS 各 88，C++11 配置 70，关闭 fiber 87 | 685/685 |
| 本机 QEMU 中的 Debian ARM64 | epoll、poll、ASan、GCC TSan、Clang TSan、mbedTLS、共享库各 88 | 616/616 |
| macOS ASan | 11 个 C、4 个 C++ 请求生命周期用例各 40 轮 | 600/600 |
| 每个平台 | 独立头文件 310 项、C++11 与 C++20 混编 8 项、10 个共享库共 590 个公开符号 | 通过 |

macOS 的 poll 后端缺少外部可轮询描述符，`ExecutorTest.LocalSubmissionSignalsExternalPoller` 在该后端跳过，在 kqueue 执行通过。最早的 macOS TSan 驱动遗漏 `allocator_may_return_null=1`，导致测试预期的超大分配失败中止进程。按仓库脚本补齐后全套通过。Linux 测试位于 ARM64 虚拟机，Windows 和原生 Linux x86-64 尚未实测。

Homebrew GoogleTest 要求 C++17，CMake 的 C++11 配置中普通 HTTP 测试目标实际编译为 C++17。为验证 C++11 调用者，在临时目录用独立断言运行原有 `serve`、`router` 和 `server` 测试函数体，开启和关闭 fiber 各 54 项，均通过 `-std=c++11 -pedantic-errors` 和 ASan。共享库与 mbedTLS 两个配置各补跑 58 个 C++20 HTTP 用例。另有 macOS 严格 C++11 50 项、C++20 7 项，Linux 严格 C++11 36 项、跨标准契约 16 项。见[严格 C++11](/private/tmp/xpp-http.ymI5Afd4/strict-http.log)和[补充 C++20](/private/tmp/xpp-http.ymI5Afd4/more-coro.log)。

双线程文件服务在 macOS ASan、TSan 和 Linux ASan 下组合 C++11、C++20 与 fiber 开关，共 12 组。每组客户端并发 12，18 层中间件分布在外层、`nest` 和 `merge`。逐字节核对 2,304 个 HTTP/1.1 和 384 个明文 HTTP/2 文件响应，大小覆盖 0 到 262,147 字节。另有 144 次 404、144 次 405、12 次流式响应期间关停重绑，累计 2,988 次请求、96,768 次中间件进出检查。见 [macOS 文件服务](/private/tmp/xpp-http.ymI5Afd4/current-files.log)和 [Linux 文件服务与手册](/private/tmp/xpp-http.ymI5Afd4/linux/doc-http.log)。

66 个 libxpp 页面及 3 份 README 中的 341 个 C++ 代码块已按内容摘要逐一匹配，306 个运行，35 个仅编译。两端分别跑了 HTTP 26 个 C++ 代码块的 28 种组合，以及 HTTP 概览、服务端和 TCP 的 25 个 C99 代码块，其中 6 个声明摘录仅编译，其余 19 个组合为 14 个可执行程序。临时证书按 Python 3.13 的校验要求声明 CA 用途，TLS 和双向 TLS 示例通过。

mdBook 122 章、94 张 Mermaid 图和 1,932 处锚点引用检查通过，内部断链为 0。Doxygen 核对了 569 个 C 函数的名称、返回类型和锚点，以及两种 `http::serve`、`into_raw` 等 C++ 签名。C 和 C++ 各有 139 和 48 条生成警告，错误为 0。mdbook-mermaid 提示与 mdBook 的构建版本差异。macOS 链接器提示本机 libnghttp2 构建目标 27.2 高于当前 27.0。154 个改动文件通过 clang-format 和 clang-tidy，另有 17 个与 HEAD 一致的 libx 文件存在格式差异。见[示例索引](/private/tmp/xpp-http.ymI5Afd4/verified-source-index.json)、[手册构建](/private/tmp/xpp-http.ymI5Afd4/current-book.log)、[API 核对](/private/tmp/xpp-http.ymI5Afd4/current-api.log)、[格式检查](/private/tmp/xpp-http.ymI5Afd4/current-format.log)和[静态检查](/private/tmp/xpp-http.ymI5Afd4/current-tidy.log)。

### HTTP 性能

Apple M4，macOS 27.0.1，Apple Clang 21，C++20 Release，h2load 1.71.0。基线为这轮 HTTP 改动前保存的程序和动态库，已包含此前的调度器改动。服务端单事件循环，客户端双线程，同机回环，未设置 CPU 亲和性。每版每档每场景各 10 轮，另有当前版 HTTP/1.1 流水线 5 轮。剔除预热后共 41,880,000 个请求，全部返回 200。逐请求重新计算 p50 和 p99，与各轮记录一致。

- 满载六组吞吐提高 4.5% 至 7.7%，p50 全部缩短。HTTP/1.1 的 `GET /ping` 从每秒 213,279 次升至 223,118 次，h2c 从 290,869 次升至 313,121 次。除 h2c 的 `GET /ping` 外，五组 p99 增加 7.5% 至 8.7%。
- 目标每秒 64,000 次时，HTTP/1.1 的 1 KiB GET 的 p99 缩短 205 微秒，h2c 同一路由增加 21 微秒。目标每秒 160,000 次时，同一路由两版实测速率相差不到 0.1%，六组 p50 缩短 5.0% 至 12.7%，p99 变化介于减少 9 微秒与增加 14 微秒之间。
- 单独用 HTTP/1.1 长连接测分配，每版每路由两轮，每轮 10,000 次请求。`GET /ping`、1 KiB GET 和 30 字节 POST 的 C++ `new`、`new[]` 调用次数分别从 41、42、58 降至 39、40、56，每请求少申请 48 字节。计数涵盖对齐和 `nothrow` 分配，范围限于 C++ 分配入口。

复现参数和数值记录在[基准手册](libxpp/bench/http/README.md)。临时结果包括[交互图表](/private/tmp/xpp-http.ymI5Afd4/accepted-performance.html)、[中位数汇总](/private/tmp/xpp-http.ymI5Afd4/accepted-performance.csv)、[满载](/private/tmp/xpp-http.ymI5Afd4/accepted/runs.csv)、[每秒 64,000 次](/private/tmp/xpp-http.ymI5Afd4/fixed-accepted/runs.csv)、[每秒 160,000 次](/private/tmp/xpp-http.ymI5Afd4/high-accepted/runs.csv)、[流水线](/private/tmp/xpp-http.ymI5Afd4/pipeline-accepted/runs.csv)和[分配统计](/private/tmp/xpp-http.ymI5Afd4/allocation/per-request.csv)。`assemble-all.py` 可从每次请求的日志重新生成图表和统计。临时目录会随系统清理。

### 工作区收尾

本轮验收结束，测试和基准进程均已退出。变更留在当前工作区。以后整理提交时，建议分别审阅 C 事件循环与调度、C++ Promise 与 Executor、I/O 与通道、容器和配套类型、TCP 监听器与 C HTTP 协议、C++ Router 与 serve、手册及 CI。保留用户对 `libdlproxy/` 的独立删除。

## HTTP 尾延迟优化

2026-12-20，用户要求查明上一轮 HTTP p99 上升的原因并优化。仍在 `main` 的
`3af6742` 工作区。上轮保留的 `before` 是旧入口，`after` 是首版 `http::serve`。
本轮以 `after` 为基线，`release` 为优化后的程序。原始数据、实验脚本和结果保存在
[本轮临时目录](/private/tmp/xpp-tail.yUh9XS0O/)，其中 `start` 是本轮改动前的代码快照。

`loop.run()` 每轮执行至多 16 个就绪任务。首版 `http::serve(...).await()`
切换到 `X_RUN_WAIT`，持续繁忙时连续 16 次单任务调度后，又在轮询前执行一批
16 个任务。先前的 `BusyReadyQueueGivesPostsAndTimersATurn` 只要求定时器早于队尾运行，
收紧断言后能复现定时器还要等 31 个任务。现在每个等待步最多调度一个任务，
第 16 个任务后以零超时检查 I/O，并处理回调和定时器。即使最后一个任务清空了队列，
等待者也能立即复查完成条件。请求头直接交给 `RequestBuilder::header`。

计时与端到端压测分开。1 KiB GET 试验中，首版 HTTP/1.1 和 h2c 繁忙区间
分别有 96.7% 和 99.4% 跑了 32 个任务，优化后上限为 16 个。两次 I/O 轮询之间
的时间中位数分别由 155.55、119.55 微秒变为 75.15、60.05 微秒。
见[轮询计时](/private/tmp/xpp-tail.yUh9XS0O/loops-final.csv)、[两项改动的独立对照](/private/tmp/xpp-tail.yUh9XS0O/isolate/runs.csv)、
[客户端日志对照](/private/tmp/xpp-tail.yUh9XS0O/client/client.csv)及[每请求分配](/private/tmp/xpp-tail.yUh9XS0O/allocation/per-request.csv)。

在旧版 `Server` 上仅把 `loop.run()` 换成 `running.await()`，h2c 的 1 KiB GET
p99 从 294 升至 324.5 微秒。仅把普通轮询前的任务数改成 32，得到 325 微秒。
两项优化各自独立计时后，首版、仅改调度、仅改请求头、两项合用的请求 p99，
HTTP/1.1 依次为 433、386、422、378 微秒，h2c 为 312、281、305.5、276.5 微秒。
HTTP/1.1 长连接每个 GET 少 8 次 C++ 分配，30 字节 POST 少 11 次。
见[切换驱动与批次的原始记录](/private/tmp/xpp-tail.yUh9XS0O/switch/runs.csv)和[对照核验](/private/tmp/xpp-tail.yUh9XS0O/verify-controls-second.log)。

### 服务启动与关停相遇

首轮 macOS TSan 在 `ServeTest.ExecutorAbortAndRuntimeShutdownReleaseTheListenerOnItsOwner`
出现一次功能断言失败。监听器绑定成功后、`serve` 首次 poll 前，Runtime 可以进入
停止状态。原来 `ServerImpl::open()` 的布尔返回值把停止和创建失败混在一起。
现在用 `xErrno` 区分，异步 `serve` 遇到 `xErrno_Cancelled` 抛 `TaskCancelled`，
同步 builder 遇到错误仍返回 `Err`。新增 `RuntimeStopBetweenBindAndFirstPollCancelsServe`
用同一任务里的 `request_stop()` 固定顺序。

在尾延迟优化前及只含性能改动的两个版本上，分别有 128 次返回普通错误。
包含关停修复的 `current` 版本交替测试两种重载，128 次均正确取消并能在原地址重绑。
两条取消用例在普通构建与 TSan 各连续通过 1,000 轮。
见[首次失败](/private/tmp/xpp-tail.yUh9XS0O/tested-tsan.log)、[三个版本对照](/private/tmp/xpp-tail.yUh9XS0O/stop-window.log)、
[普通构建](/private/tmp/xpp-tail.yUh9XS0O/startup-after.log)和[并发复测](/private/tmp/xpp-tail.yUh9XS0O/startup-tsan.log)。

### 尾延迟改动的功能验收

macOS arm64 8 套配置共 685 个 CTest 目标，Linux arm64 7 套配置共 616 个目标，
合计 1,301 项通过。macOS TSan 以修复后的全套 88 项为准。关停修复前已构建的
macOS 4 套和 Linux 5 套额外重建并跑过全部 6 个依赖 `server.h` 的目标。
后者每套再把两条取消用例各跑 100 轮。`poll` 后端没有可供外层轮询的描述符，
对应的 `LocalSubmissionSignalsExternalPoller` 用例按条件跳过。
见[逐配置记录](/private/tmp/xpp-tail.yUh9XS0O/tests.csv)、[macOS TSan 全量复测](/private/tmp/xpp-tail.yUh9XS0O/recheck-tsan.log)、
[macOS 补测](/private/tmp/xpp-tail.yUh9XS0O/refresh.log)、[Linux 补测](/private/tmp/xpp-tail.yUh9XS0O/linux/refresh.log)和[汇总核验](/private/tmp/xpp-tail.yUh9XS0O/quality.log)。

两条调度回归各跑 100 轮，另测 1,728 组轮询边界。kqueue、epoll、poll
在两端合计 6 套构建中每套通过 1,344 组就绪任务、可读管道、回调与定时器组合。
6 种语言标准和检测配置各通过 64 个 HTTP/1.1 及 64 个 h2c 重复请求头用例。
双线程文件服务共 12 组、2,988 个请求、96,768 次中间件进出检查。
见[调度回归与对照](/private/tmp/xpp-tail.yUh9XS0O/regression-current.log)、
[请求头核验](/private/tmp/xpp-tail.yUh9XS0O/headers-check.log)、
[macOS 文件服务](/private/tmp/xpp-tail.yUh9XS0O/files-current.log)及[Linux 手册与文件服务](/private/tmp/xpp-tail.yUh9XS0O/linux/doc-http.log)。

mdBook 122 章、94 张 Mermaid 图、1,932 个锚点引用通过，内部断链为 0。
Doxygen 的 C/C++ 生成分别有 139 和 48 条警告，错误为 0。
本轮改动通过 clang-format、clang-tidy 与 `git diff --check`。平台范围为 macOS
及本地虚拟机中的 Debian arm64，Windows 和 Linux x86-64 待验证。
见[手册与 API](/private/tmp/xpp-tail.yUh9XS0O/book-current.log)和[静态检查](/private/tmp/xpp-tail.yUh9XS0O/tidy-current.log)。

### 调度开销

16 项微基准每版各 8 轮。`LocalSpawn` 中位数从 162.31 到 162.08 纳秒，
`LocalExecutor` 从 155.37 到 154.62 纳秒，`LocalBatch` 从 100.12 到 100.84 纳秒。
11 项分配计数两轮均相同。另按每项每版 180,000 次测量计算 p99，
跨线程 `.then` 唤醒从 3,166 到 3,125 纳秒，`co_await` 从 3,291 到 3,292 纳秒，
跨线程任务往返从 5,291 到 5,292 纳秒。本地 `.then` 唤醒从 250 升至 292 纳秒，
`HotHandoff` 从 209 升至 250 纳秒。
见[调度耗时](/private/tmp/xpp-tail.yUh9XS0O/scheduler/times.csv)和[唤醒分位数](/private/tmp/xpp-tail.yUh9XS0O/scheduler/latencies.csv)。

### 最终构建的 HTTP 压测

`confirmed/release` 指向包含关停修复的 `current` 构建，每个场景都重新交替测量首版
`http::serve` 与最终版。主测 6,000 万个请求，另将每秒 16 万次的 HTTP/1.1
1 KiB GET 延长到每轮 48 万次，增加 1,920 万个请求。剔除预热和正文抽查后，
5,520 万条逐请求日志均为 200，关闭日志的 2,400 万次均为 2xx。分配测量逐项复现。

- 关闭日志的满载 HTTP/1.1 三个路由 p99 缩短 10.8% 至 14.2%，吞吐变化均在
  0.25% 内。h2c 两个 GET 分别增加 0.5、1 微秒，POST 缩短 8.5 微秒。
- 满载时客户端写普通文件，HTTP/1.1 和 h2c 的 1 KiB GET 分别缩短 44.5、34 微秒，
  `/ping` 分别增加 12.5、3 微秒。客户端与服务端共用同一台 M4。
- 每秒 16 万次时，HTTP/1.1 的 1 KiB GET 写日志短测 p99 在两次实验中方向相反。
  延长后写日志从 497.5 到 500.5 微秒，关闭日志从 520 到 487.5 微秒，后者 10 轮均改善。

见[复现方法和基准手册](libxpp/bench/http/README.md)、[首次实验及单项对照](/private/tmp/xpp-tail.yUh9XS0O/report.csv)、
[最终复测](/private/tmp/xpp-tail.yUh9XS0O/confirmed/report.csv)、[延长限速测量](/private/tmp/xpp-tail.yUh9XS0O/confirmed/selection.csv)、
[主测核验](/private/tmp/xpp-tail.yUh9XS0O/confirmed/verified.log)和[延长测量核验](/private/tmp/xpp-tail.yUh9XS0O/confirmed/verified-long.log)。
测试进程均已退出，代码、测试及文档留在原 `main` 工作区。

## HTTP 流式收发

2026-12-20 18:23 上海时间。#92 已合入 `f1801c4`。原目录现为
`feat/http-streaming-backpressure`，本地保留 #93 的 `libdlproxy` 删除提交
`22f3f47`，HTTP 草稿单独基于 `origin/main` 发布。本文件仅用于本地交接。

已实现 HTTP/1.1 请求读暂停、HTTP/2 分流背压、客户端 channel 上传、取消、
空请求和单块请求的队列延迟分配、请求级协议覆盖。Linux 文件应用发现的
[HTTP/2 暂停时丢数据](issues/http-h2-paused-response-replay.md) 已有独立回归，
逐字节对照移除判断时 5 次失败，恢复后 5 次通过。

阶段日志在 `/private/tmp/xpp-stream.EUpewClj`。双段转发用例另发现空 POST
会读取标准输入，普通请求和 SSE 已共用[空 POST 修复](issues/http-empty-post-source.md)。
新增同一请求双向暂停的回归用例。在两个临时对照构建中，分别去掉暂停响应或恢复响应
时保留上传暂停状态的逻辑，均 12 次提前调用上传回调。正常构建和 Release 各通过 12 次。

### 流式收发验收检查点

2026-12-20 19:02 上海时间。macOS 共享库、ASan、TSan、C++11 和 mbedTLS
串行全量 422 项通过，见 [mac-serial.log](/private/tmp/xpp-stream.EUpewClj/mac-serial.log)。
早先两套并行构建的日志测试会同时删除 `/tmp/xlog_test.log`，串行各 4 次通过后再跑全量。
Linux arm64 六套全量 509 项通过。最后四个头文件的调整仅涉及注释，38 个 HTTP 编译单元
预处理输出逐字节一致。新增双向暂停用例后，macOS 五套完整 `xhttp_test` 与各 25 次新用例
通过。Linux 已完成 `linux-focused`，见 [mac-duplex-final.log](/private/tmp/xpp-stream.EUpewClj/mac-duplex-final.log)
和 [Linux 补测](/private/tmp/xpp-stream.EUpewClj/linux/focused-asan.log)。

独立 HTTP 分支保留主线 `libdlproxy`。按脚本 CI 参数，Linux ASan 89 项通过，
退出时原有缓存的 91 次分配共 47,144 字节未释放。严格设置下，仅旧模块的测试进程失败，
22 个功能断言用例通过。以 `f1801c4` 原样构建该模块，6 处缓存分配位置及各自字节
总数均与 HTTP 版本一致。#93 单独移除该模块。见 [主线对照](/private/tmp/xpp-stream.EUpewClj/linux/baseline-check-main.log)、
[独立分支严格检查](/private/tmp/xpp-stream.EUpewClj/linux/final-pr.log) 和 [CI 参数检查](/private/tmp/xpp-stream.EUpewClj/linux/verified-pr.log)。

[应用验收](/private/tmp/xpp-stream.EUpewClj/apps-latest.log) 包括两套语法的 TCP 回显、
重试、超时及并发限制，24 组文件传输、48 组转发、3,072 次取消、C 与 C++ 手册示例。
[静态检查](/private/tmp/xpp-stream.EUpewClj/quality-final.log) 和 [文档核验](/private/tmp/xpp-stream.EUpewClj/release-verified.log)
通过。补测已全部退出，[完整核验](/private/tmp/xpp-stream.EUpewClj/matrix-verified.log)
核对了[各配置结果](/private/tmp/xpp-stream.EUpewClj/accepted-matrix.csv)、源码快照与用例数量。
Linux 的 ASan、TSan 和 C++11 重新跑完全量，其他各配置重建完整 `xhttp_test`。
另在 macOS 5 套和 Linux 7 套构建下各做 128 次双向暂停，两个协议与两种恢复顺序各 32 次。

### 调度尾延迟复核

HTTP 变更以 `f1801c4` 为对照。调度复核单独比较首版 `http::serve` 配套的 xbase、
#92 合入的 xbase 和同一份新版二进制的重复测量，三者均使用相同的当前 C++ 头文件。
之前 HTTP 高负载下每次轮询前最多执行 32 个任务的原因和修复见[上节](#http-尾延迟优化)。

[本地热测](/private/tmp/xpp-stream.EUpewClj/local-random.log) 每种操作每组 30 轮，
每轮 60,000 次，组内顺序随机。三组本地 `.then` 唤醒的各轮 p99 中位数均为 125 ns。
`HotHandoff` 同一新版的两次 p99 中位数分别为 209 ns、250 ns。两次中超过 209 ns
的样本占比中位数为 0.906% 和 1.080%，恰好跨过 1% 分界。M4 时钟为 24 MHz，
相邻时钟读数的差值 p99 为 42 ns。配对后两组 p99 差值的中位数为 0。

[混合测量](/private/tmp/xpp-stream.EUpewClj/mixed-final.log) 每组 16 轮，每项每轮 30,000 次。
三组本地 `.then`、`co_await` 和 `HotHandoff` 的 p99 中位数分别都为 125、167 和 209 ns。
跨线程 `.then` 均为 3,208 ns，`co_await` 分别为 3,292、3,312.5、3,312.5 ns。
任务跨线程往返为 5,958、5,479、5,437.5 ns，旧版和第一组新版各有 8 轮更快。
两种负载下单次约 42 ns 的台阶随运行次序和样本分布改变，本轮沿用 #92 的调度器实现。

### HTTP 流式版的最终测量

2026-12-20 19:28 上海时间。基线使用 `f1801c4` 重新编译的 C++ 目标和逐字节
核验的 C 动态库。四组共 1.2 亿次测量请求，均返回 2xx，另有预热与正文抽查。
六张表、27 行对照、图中数据和历次基准原文均经 [脚本](/private/tmp/xpp-stream.EUpewClj/confirm-tables.py)
核对。详见[基准记录](libxpp/bench/http/README.md#流式收发与请求体背压)。

- [主测](/private/tmp/xpp-stream.EUpewClj/report.csv) 4,800 万次，满载关闭日志时，六个场景吞吐提高
  11.7% 至 28.2%，请求 p99 缩短 8.4% 至 19.3%。开启逐请求文件日志时，
  HTTP/1.1 的 1 KiB GET 从 381.5 增至 495.5 微秒，10 轮都变长。
- [单项队列对照](/private/tmp/xpp-stream.EUpewClj/isolation.csv) 2,592 万次，给流式版恢复立即建队列后，
  吞吐与主线相差至多 0.81%。按需建队列后，72 次配对中吞吐全部提高，70 次 p99 降低。
- [日志去向与线程数](/private/tmp/xpp-stream.EUpewClj/logging.csv) 3,456 万次，双线程写普通文件时同时出现
  GET、POST 的 p99 上升。双线程写 `/dev/null` 或关闭日志时两个路由均降低。
  单线程写普通文件时两者缩短，单线程写 `/dev/null` 则两者变长。
- [回调分段计时](/private/tmp/xpp-stream.EUpewClj/stage-summary.csv) 1,152 万次，用临时构建在内存记录回调
  时间，48 次配对中服务端 `on_request` 至 `on_close` 的 p99 全部缩短。
  双线程写文件时，同一连接前一请求关闭到下一次请求头回调的 p99 增加。
  这个区间包括客户端与服务端的处理和等待，不能由端到端分位数相减归因。

[分配计数](/private/tmp/xpp-stream.EUpewClj/allocation-final/per-request.csv) 中空体 GET 每次少申请 10,432 字节，
30 字节回显 POST 平均少申请 19,099 字节，仅计 C++ 分配。
[上传定时器对照](/private/tmp/xpp-stream.EUpewClj/timer-final.log) 只改 libcurl 要求立即推进时的等待时间，
1 MiB 加 3 字节的 channel 请求整次耗时中位数分别降低 47.8% 和 44.5%。
所用测试与测量进程均已退出。

### 草稿 PR 与本地工作区

2026-12-20 19:42 上海时间，[#94](https://github.com/mivinci/x/pull/94) 的
10 项 CI 全部通过。Ubuntu 和 macOS 各通过 OpenSSL C++11、OpenSSL C++20、
mbedTLS C++20 和 TSan，另通过共享库导出和 clang-tidy 检查。
草稿 `feat/http-streaming` 仅有一个提交 `d359138`，父提交为 `f1801c4`，
涉及 29 个文件，新增 4 个导出。独立移除 libdlproxy 的
[#93](https://github.com/mivinci/x/pull/93) 对应 `22f3f47`，10 项 CI 也全部通过。
两个草稿均与当前主线同步、可合并，待处理评审讨论为 0。由用户决定何时转为 Ready 或合入。

工作分支 `feat/http-streaming-backpressure` 的 `76b6b4f` 含上述两组改动，
`git merge-tree --write-tree d359138 22f3f47` 与该提交的目录树相同。
本地只余本交接文件未跟踪。HTTP 流式收发本轮验收完成。
临时实验目录仍为 `/private/tmp/xpp-stream.EUpewClj`。

### 两项改动已合入主线

2026-12-20 20:06 上海时间，按用户要求将 [#93](https://github.com/mivinci/x/pull/93)
和 [#94](https://github.com/mivinci/x/pull/94) 依次压缩合并到 `main`，分别生成
`d0adb0f` 和 `eb5cbb9`。两份 PR 各通过 10 项检查，GitHub 已确认合并。
拉取后核对，`origin/main` 与本地工作分支的 `76b6b4f` 文件树完全一致。

### 异步应用验收进行中

2026-12-20 23:51 上海时间，在原目录从 `eb5cbb9` 切出 `feat/async-io-tasks`。
当前改动均在工作区。独立测试目录为 `/private/tmp/xpp-async.ExONY5hE`。
已实现 read_exact、write_all、timeout、Semaphore 与 JoinSet。两组 macOS 定向测试通过，
严格 C++11 和 C++20 都确认移动专用函数对象可用，修复了任务返回 Arc 时的解包。
接下来验证任务取消与 HTTP 生命周期，完成两种写法的帧服务器、批量客户端和流式代理，
补手册与量化数据，最后检查 macOS 和 Linux。此前 PR 的结果只供基线参考。
