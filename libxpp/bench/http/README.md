# HTTP 服务与反向代理压测

`echo_server.cpp`、`echo_server.go` 和 `hyper/src/main.rs` 分别使用 XPP、Go net/http
和 Tokio + Hyper。三个程序接受相同的端口、worker 数和可选的 TLS 证书、密钥参数。
`GET /ping` 返回 `pong`，`GET /echo?size=N` 生成 N 个 `x`，`POST /echo` 回显原始字节。
`GET /compute?seed=42` 执行 131,072 轮相同的 64 位乘加，返回 `802374099654017066`。

## 单端口多线程

用 Release 构建基准程序。下面三条启动命令分别使用单循环、四个明文 HTTP worker 和四个 HTTPS worker。每次运行一条，等程序打印监听地址后再开始施压。

```sh
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DX_BUILD_BENCHMARKS=ON -DX_TLS_BACKEND=openssl
cmake --build build-bench --target xpp_http_echo_server

./build-bench/libxpp/bench/xpp_http_echo_server 8080
./build-bench/libxpp/bench/xpp_http_echo_server 8080 4
./build-bench/libxpp/bench/xpp_http_echo_server 8443 4 cert.pem key.pem
```

指定 worker 数时，用其中一个 worker 监听，监听循环计入总预算。每个 worker 在自己的事件循环上初始化路由和可选的 TLS 上下文。一个端口接收所有连接，握手、收发和协议处理都在选定的 worker 上完成。证书和私钥用 PEM 格式，HTTPS 采用单向认证。服务在所有 worker 就绪后打印地址，初始化失败会释放监听端口。

对比 1、2、4、8 个 worker 时，固定客户端线程数、总连接数与请求大小。测握手时每个请求新建连接并关闭会话恢复，记录实际完成的握手数。测长连接时先预热，分别观察吞吐和 P99。HTTP/2 的多个流共享同一条连接，协议处理固定在所属 worker。计算路由用
[`http::dispatch`](../../../docs/libxpp/http/server.md#parallel-http2-handlers) 分发处理器。
设置 `XPP_BENCH_DISPATCH=local`、`parallel` 或 `adaptive` 可以复测同一个二进制的三种模式。
`XPP_BENCH_UPSTREAM=http://127.0.0.1:8000` 让三个程序都将请求代理到指定上游。

## 三套运行时的统一对照

从仓库根目录运行。准备带有 `IP:127.0.0.1` 的 PEM 证书。下列命令使用同一套客户端和上游。
Go 需要支持 `http.Protocols`，Rust 依赖由 Cargo.lock 固定。HTTP/3 需要
[QUIC 依赖](../../../docs/libx/quic.md#build)，仅对照 H1/H2 时可以关闭这两个开关。

```sh
cmake -S . -B build-net -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DX_BUILD_STATIC=ON -DX_BUILD_TESTS=OFF -DX_BUILD_BENCHMARKS=ON \
  -DX_TLS_BACKEND=openssl -DX_TRACING=OFF -DX_QUIC=ON -DX_HTTP3=ON
cmake --build build-net --target xpp_http_echo_server -j 4
go build -o build-net/server-go libxpp/bench/http/echo_server.go
go build -o build-net/load libxpp/bench/http/load/main.go
cargo build --release --locked --manifest-path libxpp/bench/http/hyper/Cargo.toml --target-dir build-net/rust
python3 -B libxpp/bench/http/compare.py \
  --xpp build-net/libxpp/bench/xpp_http_echo_server --go build-net/server-go \
  --hyper build-net/rust/release/xpp-hyper-echo-server --load build-net/load \
  --cert cert.pem --key key.pem --workers 1 2 4 8 --repeat 5 > build-net/http.jsonl
```

| 场景 | 每轮计时请求 | 连接 × 并发流 | 内容 |
| --- | ---: | ---: | --- |
| `h1` | 32,768 | 16 × 1 | 明文长连接，1 KiB |
| `connect` | 2,048 | 16 × 1 | 每次重新建立 TCP 连接，pong |
| `tls` | 512 | 16 × 1 | 每次完整 TLS 握手，pong |
| `https` | 16,384 | 16 × 1 | H1 长连接，1 KiB |
| `h2-hot` | 16,384 | 1 × 32 | 单连接多流，1 KiB |
| `h2-compute` | 4,096 | 1 × 32 | 单连接多流，每请求做计算 |
| `h2-many` | 16,384 | 8 × 4 | 多连接多流，1 KiB |
| `mixed` | 16,384 | 1 × 32 | 每 16 项中一项计算、15 项 pong |
| `proxy-1k` | 16,384 | 16 × 1 | 下游 H1，1 KiB |
| `proxy-64k` | 2,048 | 16 × 1 | 下游 H1，64 KiB |
| `proxy-1m` | 128 | 16 × 1 | 下游 H1，1 MiB |
| `proxy-post` | 2,048 | 16 × 1 | 下游 H1，回显 64 KiB 二进制上传 |
| `proxy-h2` | 8,192 | 1 × 32 | 下游 H2，1 KiB |

每组轮换启动顺序，同一时间只跑一个被测服务。worker 数分别控制 Runtime、GOMAXPROCS
和 Tokio 工作线程。负载进程固定 `GOMAXPROCS=4`，每个连接有独立的 Transport。
代理共用独立的 4 worker Go 上游，走明文 H1。Go 代理在 H1 上传时开启
`EnableFullDuplex`，让上游传输独占请求体的读取。三套代理均允许边收边发。

每个并发槽预热 4 次，随后以闭环方式领取请求。客户端核对每次响应的协议、状态、
完整正文和 EOF，并用 `httptrace` 核对实际新建连接数。任一不符就退出。连接复用率包含
预热。macOS 的大量短连接可耗尽临时端口，默认在短连接进程之间留 2 秒，间隔位于
计时区间之外，可用 `--short-pause` 调整。选取单独场景用 `--cases h2-compute mixed`。

JSON Lines 中 `RPS` 是成功请求数除以计时秒数。延迟单位 µs，从发起到读完整个
响应，按向上取整的百分位排名取 P50、P95、P99 和 P99.9。`ShortP99` 仅用于混合
场景的短请求。低样本量时 P99.9 可能就是最大值。`CPU` 取被测进程的用户态与内核态
总秒数，包括初始化、预热和退出。`CPU_us` 以总请求数（含预热）为分母。
`RSS` 以 MiB 表示峰值内存，macOS 取 wait4，Linux 在负载结束后读服务进程的
`/proc/PID/status` 中的 VmHWM，以免计入启动器在 exec 前的内存。

### HTTP/3 多会话

`http3.py` 令 XPP 服务在 HTTPS 端口启用 `XPP_BENCH_HTTP3=1`。使用支持 HTTP/3
和 `--parallel-max-host` 的 curl，每个进程限制为一条连接。1 会话 32 流（`h3-hot`）、
4 会话各 8 流（`h3-four`）与 8 会话各 4 流（`h3-many`）都请求 1 KiB。
`h3-compute` 用 8 会话各 4 流执行与 H2 相同的计算。脚本逐项检查 HTTP/3、200、长度、
连接数和汇总字节。每轮吞吐包含 curl 启动和握手，延迟来自 curl 的 `time_total`。
这组使用独立客户端，只比较 XPP 的 worker 配置。

```sh
python3 -B libxpp/bench/http/http3.py --curl /usr/bin/curl \
  --xpp build-net/libxpp/bench/xpp_http_echo_server --cert cert.pem --key key.pem \
  --requests 16384 --repeat 5 > build-net/http3.jsonl
```

### Linux 分配计数

使用单独的二进制复测分配。XPP 和 Hyper 通过链接器统计程序及静态库成功调用的
malloc、calloc、realloc、aligned_alloc 和 posix_memalign。realloc 计新申请的大小。
动态 TLS 等共享库内部的分配在这个范围之外。Go 在关停时读取 runtime.MemStats
中的 Mallocs 和 TotalAlloc。两类计数都包含启动与预热，按所有请求均摊。
不同内存管理器的记账范围有差异，分配数用于定位开销。

```sh
cc -O2 -std=c99 -c libxpp/bench/http/allocations.c -o build-net/allocations.o
wrap=-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=posix_memalign
cmake -S . -B build-alloc -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DX_BUILD_STATIC=ON -DX_BUILD_TESTS=OFF -DX_BUILD_BENCHMARKS=ON \
  -DX_TLS_BACKEND=openssl -DX_TRACING=OFF -DX_QUIC=ON -DX_HTTP3=ON \
  -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ $PWD/build-net/allocations.o $wrap"
cmake --build build-alloc --target xpp_http_echo_server -j 4
cargo rustc --release --locked --manifest-path libxpp/bench/http/hyper/Cargo.toml \
  --target-dir build-alloc/rust --bin xpp-hyper-echo-server -- \
  -C link-arg="$PWD/build-net/allocations.o" -C link-arg="$wrap"
python3 -B libxpp/bench/http/compare.py --allocations --repeat 3 \
  --xpp build-alloc/libxpp/bench/xpp_http_echo_server --go build-net/server-go \
  --hyper build-alloc/rust/release/xpp-hyper-echo-server --load build-net/load \
  --cert cert.pem --key key.pem > build-alloc/allocations.jsonl
```

## 多核对照结果

2026-12-28 在 10 核 Apple M4、16 GiB 内存上测试。macOS 27.0.1 使用 Apple Clang 21，
Debian ARM64 虚拟机使用 GCC 16.2、Linux 6.1、8 个 vCPU 和约 4.9 GiB 内存。
XPP 使用 C++20、`-O3 -DNDEBUG -fno-exceptions`、静态 libx、OpenSSL、QUIC 和
HTTP/3，关闭追踪。Go 1.27.3，Rust 1.96.0，Tokio 1.54.1，Hyper 1.12.0。
客户端、被测服务、可选的上游都在同一系统里跑回环。每个 worker 数代表运行时的
并行预算，操作系统调度各线程。两套系统都按上面的参数完成 860 组，各计时
9,336,320 个请求、另预热 69,120 个。所有正文和连接数校验通过。

表中每格为 **吞吐（请求/秒） / P99（µs）**，分别取 5 轮中位数并四舍五入。
不同平台分别比较。

### macOS · 4 worker

| 场景 | XPP | Go net/http | Tokio + Hyper |
| --- | ---: | ---: | ---: |
| `h1` | 177,072 / 279 | 178,155 / 315 | 188,311 / 284 |
| `connect` | 33,801 / 994 | 34,099 / 988 | 33,264 / 1,095 |
| `tls` | 10,625 / 2,806 | 10,126 / 2,924 | 12,893 / 2,273 |
| `https` | 160,621 / 305 | 171,083 / 341 | 179,136 / 302 |
| `h2-hot` | 146,869 / 463 | 101,223 / 590 | 124,651 / 520 |
| `h2-compute` | 24,093 / 1,682 | 25,570 / 2,812 | 27,975 / 2,205 |
| `h2-many` | 184,461 / 486 | 170,791 / 555 | 191,531 / 488 |
| `mixed` | 121,441 / 576 | 97,274 / 658 | 118,334 / 575 |
| `proxy-1k` | 81,096 / 424 | 58,022 / 634 | 91,641 / 390 |
| `proxy-64k` | 36,858 / 936 | 33,718 / 1,060 | 42,062 / 918 |
| `proxy-1m` | 4,870 / 6,415 | 4,602 / 6,100 | 7,097 / 5,109 |
| `proxy-post` | 19,601 / 1,677 | 22,206 / 1,748 | 28,185 / 1,542 |
| `proxy-h2` | 75,853 / 699 | 44,290 / 1,229 | 67,041 / 868 |

### Linux ARM64 虚拟机 · 4 worker

| 场景 | XPP | Go net/http | Tokio + Hyper |
| --- | ---: | ---: | ---: |
| `h1` | 224,138 / 377 | 211,832 / 403 | 265,842 / 367 |
| `connect` | 88,561 / 576 | 88,879 / 596 | 97,428 / 564 |
| `tls` | 10,322 / 3,343 | 10,378 / 3,484 | 15,653 / 2,185 |
| `https` | 209,830 / 401 | 199,550 / 430 | 248,777 / 375 |
| `h2-hot` | 135,889 / 628 | 102,874 / 750 | 104,745 / 754 |
| `h2-compute` | 23,716 / 1,879 | 25,335 / 2,896 | 27,348 / 2,278 |
| `h2-many` | 232,422 / 563 | 178,660 / 671 | 220,081 / 558 |
| `mixed` | 116,955 / 676 | 95,652 / 790 | 117,466 / 724 |
| `proxy-1k` | 97,686 / 453 | 63,344 / 717 | 109,534 / 436 |
| `proxy-64k` | 46,851 / 878 | 40,048 / 1,102 | 54,348 / 748 |
| `proxy-1m` | 5,428 / 6,904 | 6,148 / 5,821 | 6,666 / 5,659 |
| `proxy-post` | 23,614 / 1,983 | 23,330 / 1,707 | 29,405 / 1,444 |
| `proxy-h2` | 76,213 / 769 | 41,855 / 1,443 | 79,577 / 850 |

### XPP 的 HTTP/3

| 平台与场景 | 1 worker | 2 workers | 4 workers | 8 workers |
| --- | ---: | ---: | ---: | ---: |
| macOS `h3-hot` | 49,339 / 410 | 49,619 / 409 | 49,432 / 412 | 49,818 / 401 |
| macOS `h3-four` | 71,757 / 479 | 79,522 / 443 | 77,511 / 448 | 77,813 / 450 |
| macOS `h3-many` | 58,432 / 595 | 65,843 / 561 | 63,254 / 712 | 53,155 / 1,089 |
| macOS `h3-compute` | 6,473 / 5,255 | 11,888 / 3,070 | 20,040 / 1,903 | 25,876 / 2,309 |
| Linux VM `h3-hot` | 59,190 / 408 | 59,155 / 392 | 58,612 / 399 | 59,616 / 388 |
| Linux VM `h3-four` | 127,682 / 352 | 113,271 / 385 | 110,651 / 379 | 107,337 / 427 |
| Linux VM `h3-many` | 46,162 / 1,653 | 31,933 / 1,730 | 27,158 / 1,749 | 31,055 / 1,713 |
| Linux VM `h3-compute` | 6,891 / 4,985 | 13,020 / 2,832 | 21,974 / 1,773 | 29,096 / 1,977 |

四个 worker 下，Linux 虚拟机的 `h3-four` 和 `h3-many` 都保持 32 个并发流，
客户端进程数从 4 个增到 8 个后，吞吐从每秒 110,651 次降到 27,158 次。
额外五轮复测中，8 客户端共享全部 vCPU 时每秒 17,089–43,007 次，给客户端
和服务分别绑定 4 个 vCPU 后为 18,582–26,981 次。改变 CPU 亲和性、批量
发送和各 worker 直接发送均未在所有配置下提速。该组同时受客户端布局、虚拟机
调度和跨循环交接成本影响。计算场景的 8 会话能让多个 worker 同时执行处理器。

### 单连接并行和流式写入

在 macOS 上另外轮换 `XPP_BENCH_DISPATCH` 的三种模式，每组 5 轮。四个 worker
处理同一条 H2 连接时，计算路由的 Local、Parallel、Adaptive 分别为每秒 7,814、
24,182、24,157 次，P99 为 4,358、1,697、1,678 µs。混合请求的短请求 P99
分别为 604、525、532 µs。Adaptive 的计算场景平均进程 CPU 从 Local 的
129.92 µs/请求升至 148.65 µs/请求。

开发期间对流式代理做过一次四 worker 交替对照，每组 5 轮，计时请求数为上表的
两倍。原先的 4 KiB 中转写入、直接写入持有的块和再启用 TCP_NODELAY 三版，
64 KiB 响应分别为每秒 11,860、11,629、34,121 次，POST 分别为 9,718、9,803、
19,528 次。该对照使用当时版本，正式数据还包含完整单块正文的快速路径。

Linux 另用链接计数构建跑完 468 组、4,815,360 个计时请求。4 worker 的 XPP
代理转发 1 KiB、64 KiB 和 1 MiB 响应时，平均每请求分别产生 36.1、47.3 和
170.4 次分配。分块复制与协议队列仍占用内存。单独试验过合并字节存储与引用计数，
在 macOS 的 1 MiB 负载下 CPU 时间接近，RSS 从 14.33 MiB 升到 15.08 MiB，
正式版沿用现有的 `Bytes` 存储。

## Flight Recorder 开销

以相同的 Release 构建和 worker 数对照未注册、采样 1% 和全量记录三种模式。
每轮只启动其中一个进程，轮换顺序。指定 `XPP_BENCH_FLIGHT_SAMPLE` 时需要显式传入
worker 数，正常退出后会报告累计记录数和丢失数。

```sh
cmake -S . -B build-flight -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DX_BUILD_STATIC=ON -DX_TRACING=ON -DX_BUILD_BENCHMARKS=ON -DXPP_BUILD_BENCHMARKS=ON
cmake --build build-flight --target xpp_http_echo_server flight_recorder_bench
build-flight/libxpp/bench/xpp_http_echo_server 8080 4
XPP_BENCH_FLIGHT_SAMPLE=0.01 build-flight/libxpp/bench/xpp_http_echo_server 8080 4
XPP_BENCH_FLIGHT_SAMPLE=1 build-flight/libxpp/bench/xpp_http_echo_server 8080 4
```

需要检查跨 worker 调度时，在启动命令前设置 `XPP_BENCH_FLIGHT_PATH=recent.json`。
这会默认全量采样，正常退出时导出 Perfetto 快照。用小批次防止覆盖，例如
`build-net/load -url https://127.0.0.1:8443 -ca cert.pem -case compute -h2 -c 1 -m 32 -n 512`。
关停后运行 `python3 -B libxpp/bench/http/handoffs.py recent.json`。脚本要求全量、
无丢失、无覆盖的记录，按请求开始和结束核对连接所属线程，在首个响应开始至最后
一个响应结束之间计数。任务最近一次入队和下一次轮询位于不同线程时计一次交接。
该指标只统计任务调度。报文转交另见 [QUIC 工作队列](../../../docs/libx/quic.md#one-port-on-several-workers)。

测量录制开销时，在另一终端先预热，再测 131,072 次请求。每组使用独立的日志路径，逐项检查状态码，
按每轮日志第三列的微秒数计算延迟分位数。服务端与客户端同机时，两端共享 CPU。

```sh
h2load --h1 -t4 -c64 -m1 -n16384 'http://127.0.0.1:8080/echo?size=1024'
h2load --h1 -t4 -c64 -m1 -n131072 --log-file=trial.tsv 'http://127.0.0.1:8080/echo?size=1024'
```

另用 `build-flight/libxpp/bench/flight_recorder_bench --benchmark_repetitions=9`
测量直接写入和四 worker 的外部提交。每批各完成 4,096 项，后者的总窗口为 64，
每项计算 64 轮并校验整批结果。基准在计时区间外建池和预热。
并行写入用例由 1、4、8 个线程共享同一个录制器，每线程先预热 5 万条事件，
再计时写入 200 万条，并检查实际记录总数。

## 分布式 Tracing 开销

2026-12-29 在 Apple M4（10 核、16 GiB）、macOS 27.0.1 上测量。服务端使用
Apple Clang 21、C++11、`-O3 -DNDEBUG -fno-exceptions`、静态 libx 和 OpenSSL。
同机的 Go 1.27.3 客户端设置 `GOMAXPROCS=4`，校验每次响应的协议、状态码和全部
1 KiB 正文。H1 使用 32 条明文长连接，H2 使用 8 条 TLS 长连接，每条并发 4 个流。

每轮启动一个独立的 XPP 服务，预热 128 次后计时 65,536 次。每组 5 轮，按轮次
轮换五种配置的启动顺序。表中每列取五轮中位数。计时和分配统计各 100 轮，
各完成 6,553,600 次计时请求，失败数均为零。两端共享 CPU，结果包含客户端开销对
吞吐和往返延迟的影响。

- `off` 在编译时关闭 Tracing。其余四种配置使用同一份开启 Tracing 的二进制。
- `local` 使用默认的本地 Flight Recorder。后三种配置使用
  [分布式追踪](../../../docs/libxpp/tracing.md#distributed-tracing)和同一个录制器，
  分别以 0%、1%、100% 的概率采样新根。客户端不发 `traceparent`，仅传播模式仍生成
  有效的上下文。这里测量入站请求，跨进程扇出另有[三进程联测](../tracing/test_distributed.py)。
- 延迟和每请求 CPU 的单位为 µs，RSS 为服务进程峰值 MiB。CPU、分配次数和分配字节
  取服务进程全生命周期总量，除以 65,664。分配单独用 macOS 的 dyld 拦截统计，
  包含启动和录制器缓冲区。测试期间执行内存录制，快照写盘和 OTLP 发送另测。

| 协议 | Worker | 模式 | 请求/秒 | P50 | P95 | P99 | P99.9 | CPU/请求 | RSS | 分配/请求 | B/请求 |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| H1 | 1 | `off` | 205,293 | 140.0 | 317.0 | 459.9 | 605.2 | 4.68 | 3.08 | 16.01 | 2,612 |
| H1 | 1 | `local` | 199,077 | 145.5 | 314.0 | 465.8 | 614.1 | 4.86 | 4.69 | 16.01 | 2,884 |
| H1 | 1 | `propagation-only` | 196,539 | 147.2 | 316.5 | 460.4 | 594.1 | 4.91 | 3.23 | 17.01 | 3,268 |
| H1 | 1 | `1%` | 196,570 | 147.9 | 317.5 | 460.2 | 589.0 | 4.92 | 3.41 | 17.03 | 3,271 |
| H1 | 1 | `100%` | 185,396 | 158.5 | 317.8 | 463.4 | 581.8 | 5.25 | 4.77 | 19.01 | 3,567 |
| H1 | 4 | `off` | 192,369 | 147.5 | 349.9 | 496.8 | 638.6 | 17.29 | 3.28 | 16.01 | 2,613 |
| H1 | 4 | `local` | 187,320 | 152.4 | 356.3 | 501.6 | 645.0 | 17.64 | 9.38 | 16.01 | 2,885 |
| H1 | 4 | `propagation-only` | 186,623 | 153.4 | 359.3 | 506.7 | 657.5 | 17.67 | 3.41 | 17.01 | 3,269 |
| H1 | 4 | `1%` | 187,304 | 152.5 | 358.3 | 508.3 | 653.6 | 17.77 | 3.64 | 17.03 | 3,272 |
| H1 | 4 | `100%` | 178,930 | 159.1 | 373.0 | 519.1 | 673.1 | 18.46 | 9.47 | 19.01 | 3,568 |
| H2 | 1 | `off` | 168,958 | 175.7 | 317.0 | 449.3 | 540.3 | 5.81 | 8.08 | 30.55 | 5,054 |
| H2 | 1 | `local` | 162,063 | 185.0 | 326.6 | 459.7 | 559.6 | 6.08 | 9.78 | 30.55 | 5,382 |
| H2 | 1 | `propagation-only` | 160,722 | 186.3 | 328.8 | 462.0 | 553.0 | 6.12 | 8.28 | 31.55 | 5,766 |
| H2 | 1 | `1%` | 158,847 | 187.3 | 337.5 | 468.6 | 583.3 | 6.18 | 8.48 | 31.57 | 5,769 |
| H2 | 1 | `100%` | 149,124 | 201.8 | 344.6 | 480.2 | 567.2 | 6.61 | 9.84 | 33.55 | 6,065 |
| H2 | 4 | `off` | 183,372 | 155.1 | 352.1 | 490.7 | 616.2 | 17.55 | 8.95 | 30.71 | 5,066 |
| H2 | 4 | `local` | 178,715 | 158.9 | 360.3 | 488.8 | 621.9 | 18.07 | 14.94 | 30.71 | 5,394 |
| H2 | 4 | `propagation-only` | 177,558 | 157.9 | 361.2 | 498.1 | 628.8 | 18.11 | 9.02 | 31.71 | 5,778 |
| H2 | 4 | `1%` | 178,008 | 158.5 | 361.0 | 490.8 | 624.8 | 18.17 | 9.33 | 31.73 | 5,781 |
| H2 | 4 | `100%` | 170,912 | 162.7 | 378.5 | 509.0 | 644.3 | 19.17 | 15.03 | 33.71 | 6,077 |

相对 `off`，四个 worker 采样 1% 时，H1 和 H2 吞吐分别下降 2.6% 和 2.9%，
每请求增加约 1.02 次分配。全量采样时，吞吐分别下降 7.0% 和 6.8%。所有轮次的
录制器 `dropped` 均为零。滚动窗口允许覆盖最早的记录。

复测时准备含 `IP:127.0.0.1` 的证书。将每轮 JSON 和录制器诊断分别保存。

```sh
for mode in OFF ON
do
  cmake -S . -B "build-tracing-$mode" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=11 -DCMAKE_CXX_EXTENSIONS=OFF -DX_BUILD_STATIC=ON \
    -DX_BUILD_TESTS=OFF -DX_BUILD_BENCHMARKS=ON -DX_TLS_BACKEND=openssl \
    -DXPP_ENABLE_EXCEPTIONS=OFF -DX_TRACING="$mode"
  cmake --build "build-tracing-$mode" --target xpp_http_echo_server -j 4
done
go build -o build-tracing-ON/load libxpp/bench/http/load/main.go
set -- --off build-tracing-OFF/libxpp/bench/xpp_http_echo_server \
  --on build-tracing-ON/libxpp/bench/xpp_http_echo_server --load build-tracing-ON/load \
  --cert cert.pem --key key.pem --cases h1 h2 --workers 1 4 --requests 65536 --repeat 5
python3 -B libxpp/bench/http/tracing.py "$@" > timing.jsonl 2> timing.log
cc -std=c99 -O2 -dynamiclib libxpp/bench/http/allocations.c -o build-tracing-ON/allocations.dylib
python3 -B libxpp/bench/http/tracing.py "$@" --alloc-dylib build-tracing-ON/allocations.dylib \
  > allocations.jsonl 2> allocations.log
```

Linux 可按[链接计数方法](#linux-分配计数)分别构建带计数器的两个版本，再使用
`--allocations`。按 `case`、`workers`、`mode` 和 `repeat` 关联两轮数据。

## M4 单事件循环测量方法

2026-12-20 在 Apple M4、macOS 27.0.1 上，用 Apple Clang 21 编译 C++20 Release
版本（`-O3 -DNDEBUG`，开启 fiber，OpenSSL 后端）。各阶段分别保存对应的程序和
动态库，每次对照重新测量基线。

客户端和服务端在同机通过回环通信。服务端使用一个事件循环，h2load 1.71.0
使用两个线程，操作系统负责分配 CPU。HTTP/1.1 使用 64 个连接，每个连接最多
一个在途请求。明文 HTTP/2 使用 8 个连接，每个连接最多 8 个并发流。

每轮交替安排版本顺序，先验证三个路由的响应正文，每个协议另预热 10,000 次。
吞吐取 h2load 报告的请求速率，延迟从发起请求算到收到完整响应。启用逐请求日志时，
每轮将耗时排序，按向上取整的百分位排名读出 p50 与 p99。关闭日志时直接取 h2load
报告的分位数。除另有说明外，各数均取 10 轮中位数。

## 流式收发与请求体背压

### 服务端分配

以 `f1801c4` 为基线。此前即使请求体为空，服务端也会为 256 个通道槽位申请
10,256 字节。现在先保留第一块数据。若处理器首次轮询前请求体已结束并且至多
有一块数据，`Body` 直接交付剩余字节。分块到达的请求和提前启动的处理器仍使用
有界队列。队满时，HTTP/1.1 暂停连接读取，h2c 暂缓归还对应流的接收额度。

每版两轮，每轮复用一条 HTTP/1.1 连接。每个路由预热 200 次，随后逐次验证
10,000 个响应的状态和正文。表中取每请求均值，计入 C++ `new` 和 `new[]`，
包括对齐分配及 `nothrow`。C 库直接调用的 `malloc` 单独计算时需要另行采样。

| 路由 | 分配次数，基线 → 流式版 | 申请字节数，基线 → 流式版 | 字节降幅 |
| --- | ---: | ---: | ---: |
| GET /ping | 31 → 28 | 12,405 → 1,973 | 84.1% |
| GET /echo?size=1024 | 32 → 29 | 14,467 → 4,035 | 72.1% |
| POST /echo，30 字节 | 45 → 32.001 | 21,202 → 2,103 | 90.1% |

POST 的两轮平均申请量为 2,102 和 2,103.9 字节。即使正文很短，收包时机也会影响
通道的创建。分配字节数是各次申请大小的总和，进程峰值内存需要单独测量。

### 旧版 libcurl 客户端上传耗时

以下数据记录迁移前的定时器调整。原生客户端的协议和负载对照见[客户端验收](../../../todos/native-http-client.md)。

保持流式实现和客户端输入相同，仅改变 libcurl 要求立即推进时的定时器设置。
旧设置将 0 毫秒延后到 1 毫秒。新设置将 0 毫秒定时器交给事件循环异步执行，
避免在当前回调中重入 libcurl。

在同一事件循环内复用连接。每次提交 1 MiB 加 3 字节的二进制正文，
`Once` 直接传入字节，`Channel` 预先放入同一块字节并关闭发送端。
从 `client.post` 调用开始计时，到服务端逐字节核对、客户端读完并验证回复为止。
每版每个协议启动 6 次进程，每次每种输入预热 2 次、测量 5 次。表中为 30 次中位数。

| 协议 | 输入 | 1 ms 定时器 | 0 ms 定时器 | 耗时降幅 |
| --- | --- | ---: | ---: | ---: |
| HTTP/1.1 | Once | 2.546 ms | 1.205 ms | 52.7% |
| HTTP/1.1 | Channel | 3.127 ms | 1.632 ms | 47.8% |
| h2c | Once | 3.389 ms | 1.743 ms | 48.6% |
| h2c | Channel | 3.514 ms | 1.950 ms | 44.5% |

### 流式版的吞吐和请求延迟

每版每轮发起 120,000 次请求，POST 回显 30 字节。箭头从 `f1801c4` 指向流式版。
前三列数值使用关闭逐请求日志的 h2load，最后一列让 h2load 写普通文件后重测。
吞吐单位为请求/秒，延迟单位为微秒。

| 协议 | 路由 | 吞吐 | p50 | p99 | 写日志的 p99 |
| --- | --- | ---: | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 219,173 → 249,232 | 290 → 254 | 327 → 299.5 | 490 → 402.5 |
| HTTP/1.1 | GET /echo?size=1024 | 198,616 → 221,856 | 320 → 286 | 356.5 → 324.5 | 381.5 → 495.5 |
| HTTP/1.1 | POST /echo | 196,030 → 237,657 | 324.5 → 266.5 | 365 → 314.5 | 431.5 → 468 |
| h2c | GET /ping | 294,430 → 354,696 | 215 → 176 | 238.5 → 198 | 281 → 289.5 |
| h2c | GET /echo?size=1024 | 250,038 → 281,283 | 253 → 225.5 | 272 → 245 | 277 → 278 |
| h2c | POST /echo | 247,087 → 316,711 | 256 → 198 | 280 → 226 | 291.5 → 289.5 |

关闭日志时，六组吞吐增加 11.7% 至 28.2%，p99 缩短 8.4% 至 19.3%。
写日志时，HTTP/1.1 的 1 KiB GET 在 10 轮中都出现了更长的 p99。
将该路由限速为每连接每秒 2,500 次，每轮延长到 480,000 次请求，两版实际吞吐
均约为每秒 159,600 次。关闭日志时 p99 从 487 降到 432 微秒，10 轮均缩短。
写日志时从 485 增到 497.5 微秒，10 轮中有 8 轮变长。

满载和限速两组共 4,800 万次请求，均返回 2xx，各轮响应体总长度符合预期。
其中 2,400 万条逐请求日志的状态码均为 200。

### 单独测量请求体队列的成本

在流式版的 `srv_on_request_cb` 中，创建 `ReqState` 后立即调用一次
`conn->open_channel()`，得到一个每请求都建队列的对照版本。三版轮换顺序，
每个路由各测 12 轮，每轮 120,000 次，关闭逐请求日志。下表均为各轮 p99 的
中位数，单位为微秒。

| 协议 | 路由 | `f1801c4` | 流式版立即建队列 | 流式版按需建队列 |
| --- | --- | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 324.5 | 326.5 | 298.5 |
| HTTP/1.1 | GET /echo?size=1024 | 359 | 360 | 325 |
| HTTP/1.1 | POST /echo | 363 | 365.5 | 314 |
| h2c | GET /ping | 236 | 239.5 | 196 |
| h2c | GET /echo?size=1024 | 274 | 275.5 | 243.5 |
| h2c | POST /echo | 281.5 | 281 | 223.5 |

立即建队列时，六组吞吐与基线相差至多 0.81%。按需创建后，相对立即创建，
六组吞吐提高 11.5% 至 28.4%，p99 缩短 8.6% 至 20.5%。
在同轮同路由的 72 次比较中，吞吐全部提高，70 次 p99 缩短。
这组对照共 2,592 万次请求，均返回 2xx，响应体总长度符合预期。

### 客户端写日志对 HTTP/1.1 的影响

固定 64 条连接，每轮每版复用同一服务进程，轮换 h2load 的线程数和日志去向。
每个组合每轮 120,000 次，共 12 轮、3,456 万次，均返回 2xx，响应体总长度符合预期。
表中为端到端 p99，单位为微秒，箭头从 `f1801c4` 指向流式版。

| 客户端线程 | 路由 | 关闭日志 | `--log-file=/dev/null` | 写普通文件 |
| ---: | --- | ---: | ---: | ---: |
| 2 | GET /echo?size=1024 | 356 → 324.5 | 361.5 → 326 | 386.5 → 492.5 |
| 2 | POST /echo | 363 → 313 | 362.5 → 314.5 | 424.5 → 473 |
| 1 | GET /echo?size=1024 | 361 → 326.5 | 368 → 404 | 637 → 508 |
| 1 | POST /echo | 369 → 306.5 | 382.5 → 566 | 688 → 398.5 |

双线程写普通文件时，1 KiB GET 有 10 轮 p99 变长，POST 有 11 轮变长。
改写到 `/dev/null` 后，两个路由各有 11 轮缩短。流式版的双线程 1 KiB GET
从关闭日志改为写普通文件，h2load 每请求消耗的内核 CPU 时间从 4.01 增至
6.53 微秒，实际吞吐从每秒 224,523 增至 225,970 次。
单线程写文件时，该路由两版吞吐均约为每秒 18.2 万次，p99 的变化方向反转。

另在两版各自的 `srv_on_request_cb` 和 `srv_on_close_cb` 入口，把请求上下文地址
和单调时钟读数记在内存中，服务结束后写出。每轮用双线程 h2load，按上述两条路由
交替测量关闭日志和写文件，共 12 轮、1,152 万次。每轮每组 64 条连接各完成
1,875 次请求。按连接匹配回调，分别计算以下三个区间的 p99，单位为微秒。

| 路由 | 客户端日志 | 客户端端到端 | 服务端 on_request 至 on_close | 同一连接 on_close 至下一次 on_request |
| --- | --- | ---: | ---: | ---: |
| GET 1 KiB | 关闭 | 365.5 → 321.5 | 298.2 → 261.4 | 109.0 → 101.9 |
| GET 1 KiB | 写文件 | 371.5 → 482 | 258.4 → 206.9 | 238.1 → 343.9 |
| POST 30 B | 关闭 | 365.5 → 308 | 291.1 → 232.0 | 115.1 → 103.5 |
| POST 30 B | 写文件 | 405.5 → 486 | 251.1 → 97.3 | 303.4 → 357.4 |

服务端从收到请求头到写完响应的 p99 在 48 次配对中均缩短。双线程写文件时，
两次请求之间的间隔变长。这段时间涵盖客户端收发和日志处理、回环传输以及服务端
再次读到请求头前的等待。三个分位数独立计算，不能相加。比较同机端到端延迟时，
需要同时固定客户端线程数和日志去向。

## M4 上的尾延迟优化

旧入口用 `loop.run()` 驱动事件循环，每轮最多运行 16 个就绪任务再检查 I/O。
首版 `http::serve(...).await()` 通过 `X_RUN_WAIT` 驱动。队列持续有任务时，
它先逐个运行 16 个任务，再进入一次普通轮询，在检查 I/O 前又运行最多 16 个。
一次轮询可以服务更多任务，但刚错过上次轮询的请求要多等一批任务。
现在第 16 个任务结束后即以零超时检查 I/O，处理完成回调和定时器。
请求头也直接写入 `RequestBuilder`，省去临时
`HeaderMap` 和第二次复制、转换字段名的开销。

先保留旧版 `Server` 和路由，只把 `loop.run()` 换成 `running.await()`。
满载 h2c 的 1 KiB GET 在 6 轮逐请求日志测量中，p50 从 247.5 降至 240 微秒，
p99 从 294 增至 324.5 微秒。保留 `loop.run()`，把每批任务数从 16 增至 32，
得到的 p99 为 325 微秒。
反过来，把首版 `http::serve` 提交给 `spawn`，再用 `loop.run()` 驱动，
同一请求的 p99 从 316.5 降至 283.5 微秒。

单独给轮询入口加计时，满载 1 KiB GET 每轮 120,000 次、每版 6 轮。
略去开头和结尾各约 1,500 个任务，统计相邻两次轮询之间有就绪任务且下一次
轮询超时为零的区间。HTTP/1.1 和 h2c 分别有 96.7% 和 99.4% 的区间执行了
32 个任务，优化后上限为 16 个。下表是**轮询间隔**，单位为微秒。

| 协议 | p50，首版 → 仅改调度 → 两项优化 | p99，首版 → 仅改调度 → 两项优化 |
| --- | ---: | ---: |
| HTTP/1.1 | 155.6 → 80 → 75.2 | 184.9 → 100.2 → 96.5 |
| h2c | 119.6 → 62.5 → 60.1 | 145.6 → 84.5 → 80.2 |

另用未加计时的 Release 程序做 8 轮对照，客户端记录逐请求日志。下表各列
为同一 1 KiB GET 的**请求 p99**，单位为微秒。

| 协议 | 首版 | 仅改调度 | 仅改请求头 | 两项优化 |
| --- | ---: | ---: | ---: | ---: |
| HTTP/1.1 | 433 | 386 | 422 | 378 |
| h2c | 312 | 281 | 305.5 | 276.5 |

### 满载下的吞吐和请求延迟

每版每个场景每轮 120,000 次。箭头左侧为首版 `http::serve`，右侧为优化后的结果。
吞吐单位为请求/秒，延迟单位为微秒。前三个指标使用逐请求日志，
最后一列用相同参数关闭日志后重测。

| 协议 | 路由 | 吞吐 | p50 | p99 | 关闭日志的 p99 |
| --- | --- | ---: | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 222,746 → 223,544 | 276 → 273 | 479 → 493.5 | 378 → 325.5 |
| HTTP/1.1 | GET /echo?size=1024 | 198,705 → 202,805 | 318 → 309.5 | 435.5 → 387 | 401 → 357 |
| HTTP/1.1 | POST /echo | 199,336 → 205,216 | 316 → 304 | 452 → 430 | 415 → 360.5 |
| h2c | GET /ping | 312,387 → 306,180 | 169 → 171 | 281 → 282.5 | 235.5 → 237.5 |
| h2c | GET /echo?size=1024 | 256,910 → 255,752 | 230.5 → 234.5 | 315.5 → 279 | 270.5 → 271 |
| h2c | POST /echo | 248,586 → 253,941 | 236 → 234.5 | 328.5 → 292.5 | 283.5 → 281.5 |

记录日志时，1 KiB GET 和 POST 的 p99 降低 4.9% 至 11.6%，两个 `/ping`
分别增加 14.5 和 1.5 微秒。关闭日志时，HTTP/1.1 三个路由每轮的 p99 都缩短，
中位数降低 11.0% 至 13.9%，h2c 三组变化均在 2 微秒内。六组吞吐变化均在 0.8% 内。

同机运行时，客户端写日志会改变负载。以 HTTP/1.1 `/ping` 为例，另做 10 轮对照，
每轮每版复用同一个服务进程，轮换双线程客户端的输出方式。关闭日志时，p99 从
381 降至 326.5 微秒，写入 `/dev/null` 时从 379 降至 332.5 微秒，写入普通文件时
从 480 升至 492.5 微秒。用满载日志计算的 p99 与同一次运行的 h2load 报告
相差最多 1 微秒。比较版本时应固定日志设置。

### 延长满载测量

关闭逐请求日志，将每轮请求数提高到 600,000，轮换三个版本的顺序，共 6 轮。
下表为请求 p99 的中位数，单位为微秒。

| 协议 | 路由 | 原版 `loop.run()` | 首版 `http::serve` | 优化后 |
| --- | --- | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 347 | 376 | 324.5 |
| HTTP/1.1 | GET /echo?size=1024 | 380 | 398 | 355.5 |
| HTTP/1.1 | POST /echo | 386.5 | 415 | 364.5 |
| h2c | GET /ping | 242 | 233.5 | 232 |
| h2c | GET /echo?size=1024 | 283.5 | 268.5 | 273.5 |
| h2c | POST /echo | 293.5 | 283.5 | 276.5 |

相对首版 `http::serve`，HTTP/1.1 三个路由的 p99 在每轮都缩短，吞吐变化均在
0.5% 内。h2c 的 1 KiB GET 在 6 轮中有 5 轮变慢，中位数增加 5 微秒，
吞吐降低 0.9%。这组负载下，更频繁的 I/O 轮询对 h2c 的收益取决于路由。

### 固定请求速率和流水线

限速时启用逐请求日志。两版在同一场景的实测速率相差小于 0.1%。
下表为请求 p99，单位为微秒，每轮请求数与目标每秒速率相同。

| 协议 | 路由 | 每秒 64,000 次 | 每秒 160,000 次 |
| --- | --- | ---: | ---: |
| HTTP/1.1 | GET /ping | 761 → 765 | 502 → 493.5 |
| HTTP/1.1 | GET /echo?size=1024 | 1,108.5 → 1,013.5 | 478.5 → 463 |
| HTTP/1.1 | POST /echo | 1,121.5 → 994 | 494.5 → 493.5 |
| h2c | GET /ping | 537.5 → 530.5 | 295.5 → 291.5 |
| h2c | GET /echo?size=1024 | 541.5 → 523.5 | 333 → 320.5 |
| h2c | POST /echo | 542 → 520.5 | 333.5 → 295 |

每秒 64,000 次时，HTTP/1.1 的慢请求集中在每轮开头。单看日志中间 90% 的记录，
1 KiB GET 的 p99 从 769.5 降到 756 微秒，POST 从 751.5 降到 747.5 微秒。
把每轮延长到 192,000 次并关闭日志后，6 轮中位数分别从 758.5 变为 756 微秒、
从 778 变为 779.5 微秒。该档短测的降幅受起始阶段影响。相同长测下，h2c 的
1 KiB GET 和 POST 分别从 634 降到 523 微秒、从 620 降到 515 微秒。

HTTP/1.1 流水线另测 6 轮，8 个连接，每个连接设置最多 8 个在途请求。
每轮 120,000 次，`/ping` 的 p99 从 334.5 降到 320 微秒，1 KiB GET 从
371.5 降到 352.5 微秒。每轮 120,000 次的满载和流水线加上两档限速共 60,000,000 个请求，
其中 45,600,000 条日志逐条核对为 200，关闭日志的 14,400,000 次均为 2xx。
计数排除预热、正文校验、延长测量和各项单独对照。

### 每请求分配

用下文相同的 HTTP/1.1 长连接方法复测。客户端发送的请求头会影响分配次数。

| 路由 | C++ 分配次数，首版 → 优化后 | 申请字节数，首版 → 优化后 |
| --- | ---: | ---: |
| GET /ping | 39 → 31 | 12,658 → 12,405 |
| GET /echo?size=1024 | 40 → 32 | 14,720 → 14,467 |
| POST /echo | 56 → 45 | 21,485 → 21,202 |

### 最终构建复测

修正 Runtime 在 `serve` 首次轮询前停止时的取消结果后，重新编译 Release，
按相同参数和首版 `http::serve` 再做对照。两轮分配计数与上表逐项一致。

关闭日志时，HTTP/1.1 的 `/ping`、1 KiB GET、POST 的 p99 分别从 380.5、401.5、
416 微秒降到 326.5、358、364 微秒。三个路由分别在 10 轮中的 9、10、9 轮改善，
吞吐变化均在 0.25% 内。h2c 的两个 GET 分别增加 0.5 和 1 微秒，POST 缩短 8.5 微秒。

启用逐请求日志时，HTTP/1.1 和 h2c 的 1 KiB GET 的 p99 分别从 433.5、315 微秒降到
389、281 微秒。两个协议的 `/ping` 分别增加 12.5、3 微秒。

目标每秒 160,000 次时，HTTP/1.1 的 1 KiB GET 在首次测量中缩短了 15.5 微秒，
复测时从 478 升至 490 微秒。于是将每轮延长到 480,000 次，每版每轮复用同一服务进程，
交替开启和关闭客户端日志。记录日志时，p99 从 497.5 升至 500.5 微秒，10 轮中有
6 轮缩短。关闭日志后，10 轮均缩短，中位数从 520 降至 487.5 微秒。
两种日志设置下，两版的实测速率差均小于 0.1%。

复测共 79,200,000 个请求，含与首次测量对应的 60,000,000 次和延长限速测量的
19,200,000 次。逐条核对的 55,200,000 条日志均为 200，其余 24,000,000 次均为 2xx。

## 引入 http::serve 时的 M4 历史基准

此处比较原有 `Server` 入口与首版 `http::serve`，包括当时 C 协议实现和 C++ 请求处理的改动。
三档对照和单独的 HTTP/1.1 流水线测量共记录 41,880,000 个请求，逐条核对均为 200。
这个总数排除了预热、正文核对和单独的分配计数。

### 满载

每版每个场景每轮请求 120,000 次。吞吐单位为请求/秒，延迟单位为微秒。

| 协议 | 路由 | 吞吐，原版 → 首版 serve | 变化 | p50，原版 → 首版 serve | p99，原版 → 首版 serve |
| --- | --- | ---: | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 213,279 → 223,118 | +4.6% | 292.5 → 275.5 | 447 → 481.5 |
| HTTP/1.1 | GET /echo?size=1024 | 190,258 → 200,661 | +5.5% | 328.5 → 316 | 402.5 → 435 |
| HTTP/1.1 | POST /echo | 186,718 → 199,580 | +6.9% | 334.5 → 316.5 | 424.5 → 456.5 |
| h2c | GET /ping | 290,869 → 313,121 | +7.7% | 195.5 → 167 | 283.5 → 281.5 |
| h2c | GET /echo?size=1024 | 244,967 → 256,284 | +4.6% | 247.5 → 231 | 292.5 → 317 |
| h2c | POST /echo | 237,902 → 248,643 | +4.5% | 253.5 → 237 | 303.5 → 330 |

满载时六组吞吐提高 4.5% 至 7.7%，p50 均缩短。除 h2c 的 `GET /ping` 外，
其余五组 p99 增加 7.5% 至 8.7%。满载下两版单位时间内完成的请求数不同。

另用首版 `http::serve` 验证 HTTP/1.1 流水线。8 个连接各保持最多 8 个在途请求，
`GET /ping` 每轮 120,000 次，5 轮共 600,000 次均返回 200。
各轮中位数为每秒 223,896 次，p50 为 280 微秒，p99 为 334 微秒。

### 目标每秒 64,000 次

每版每个场景每轮请求 64,000 次。h2load 的 `--rps` 按连接限速，
HTTP/1.1 每连接设为 1,000，h2c 每连接设为 8,000。

| 协议 | 路由 | 实际请求/秒，原版 → 首版 serve | p50 微秒，原版 → 首版 serve | p99 微秒，原版 → 首版 serve |
| --- | --- | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 63,601 → 63,621 | 538.5 → 539.5 | 766 → 765.5 |
| HTTP/1.1 | GET /echo?size=1024 | 63,542 → 63,570 | 472.5 → 476.5 | 1,149 → 944 |
| HTTP/1.1 | POST /echo | 63,527 → 63,529 | 494.5 → 505.5 | 1,049 → 1,082 |
| h2c | GET /ping | 63,683 → 63,685 | 329.5 → 314.5 | 541.5 → 537 |
| h2c | GET /echo?size=1024 | 63,671 → 63,669 | 357.5 → 353.5 | 525.5 → 546.5 |
| h2c | POST /echo | 63,671 → 63,671 | 356.5 → 351.5 | 529 → 536 |

HTTP/1.1 的 1 KiB GET 在 10 轮中有 7 轮 p99 缩短，中位数下降 205 微秒。
h2c 的 1 KiB GET 与 POST 在 10 轮中 p99 都变长，中位数分别增加 21 和 7 微秒。

### 目标每秒 160,000 次

每版每个场景每轮请求 160,000 次。HTTP/1.1 每连接设为 2,500，h2c 每连接设为 20,000。

| 协议 | 路由 | 实际请求/秒，原版 → 首版 serve | p50 微秒，原版 → 首版 serve | p99 微秒，原版 → 首版 serve |
| --- | --- | ---: | ---: | ---: |
| HTTP/1.1 | GET /ping | 158,712 → 158,779 | 295 → 274 | 482.5 → 496.5 |
| HTTP/1.1 | GET /echo?size=1024 | 158,612 → 158,661 | 331 → 314.5 | 488 → 479 |
| HTTP/1.1 | POST /echo | 158,618 → 158,663 | 336 → 313 | 494 → 505 |
| h2c | GET /ping | 159,041 → 159,003 | 183.5 → 164.5 | 281 → 294.5 |
| h2c | GET /echo?size=1024 | 158,842 → 158,979 | 245 → 214 | 334.5 → 335 |
| h2c | POST /echo | 158,857 → 158,931 | 251.5 → 226 | 321 → 329.5 |

同一路由两版的实际吞吐相差不到 0.1%。六个场景每轮的 p50 都缩短，
中位数降幅为 5.0% 至 12.7%。p99 变化介于减少 9 微秒和增加 14 微秒之间。
h2c 的 `GET /ping` 在 10 轮中 p99 都变长，增加了 13.5 微秒。

### HTTP/1.1 每请求分配

分配计数与延迟测量分开进行。客户端复用同一条长连接，每个路由预热 200 次，
再测 10,000 次，两轮交换版本顺序，逐次校验响应正文。两轮计数一致。

| 路由 | C++ 分配次数，原版 → 首版 serve | 申请字节数，原版 → 首版 serve |
| --- | ---: | ---: |
| GET /ping | 41 → 39 | 12,706 → 12,658 |
| GET /echo?size=1024 | 42 → 40 | 14,768 → 14,720 |
| POST /echo | 58 → 56 | 21,533 → 21,485 |

计数覆盖服务进程的 `new` 和 `new[]`，含 `nothrow` 和对齐分配。C 层和依赖库
直接调用的 `malloc` 在计数范围之外。详见[每请求分配记录](../../../todos/http-server-per-request-allocations.md)。

## 早期 wrk 测量环境

- 机器：macOS（Apple Silicon M3，12 核）
- 构建：`build-bench`（Release，`-DX_BUILD_BENCHMARKS=ON`，per-module Google Benchmark 关闭）
- 负载工具：wrk 4.2.0（kqueue）
- Go：`go build echo_server.go`，`GOMAXPROCS` 分别设 1（单核）和默认（多核）
- xpp server：单事件循环（单线程）

## 早期 wrk 压测命令

```bash
# server
./build-bench/libxpp/bench/xpp_http_echo_server 8080        # xpp
/tmp/go_echo_server 8081                                # Go（GOMAXPROCS=1 或默认）

# 负载（t4/c100 是默认；高并发档位单独指定）
wrk -t4 -c100  -d10s http://127.0.0.1:8080/ping
wrk -t4 -c500  -d10s http://127.0.0.1:8080/ping
wrk -t4 -c1000 -d10s http://127.0.0.1:8080/ping
wrk -t8 -c2000 -d10s http://127.0.0.1:8080/ping
wrk -t4 -c100  -d10s "http://127.0.0.1:8080/echo?size=1024"
wrk -t4 -c100  -d10s -s post.lua http://127.0.0.1:8080/echo
```

`post.lua`：

```lua
wrk.method = "POST"
wrk.body = "hello-world-payload-1234567890"
wrk.headers["Content-Type"] = "text/plain"
```

## M3 上的早期 wrk 结果（QPS）

### GET /ping

| 并发 | xpp（1 核，CPU ~99%） | Go 单核（GOMAXPROCS=1） | Go 多核（12 核） |
| ------ | ---------------------- | ------------------------ | ----------------- |
| c100 | **77.9k** | 71.2k | 72.9k（CPU 240%） |
| c500 | **70.8k** | 68.4k | 69.4k（CPU 226%） |
| c1000 | **70.3k** | 65.9k | 68.8k |
| c2000 (t8) | **68.5k** | 64.5k（270 read errors） | 63.2k |

### GET /echo?size=1024（c100）

| 指标 | xpp | Go 单核 |
| ------ | ----- | -------- |
| QPS | **73.1k** | 64.9k |
| 吞吐 | **75.9 MB/s** | 70.7 MB/s |

### POST /echo（c100）

| 指标 | xpp | Go 单核 |
| ------ | ----- | -------- |
| QPS | **70.9k** | 66.7k |

### 早期观测

在这组 M3 测量中，100 个并发连接下 xpp 的 `GET /ping` 为 77.9k QPS，
Go 默认配置为 72.9k QPS。同一负载下 C 服务端 `libx/bench/http/http_bench_server.cpp`
测得 85.4k QPS。另一次 30 秒、212 万个请求的运行中，xpp 的 RSS 从 22,976 KB
变为 22,928 KB。这些数字对应当时的代码、硬件和 wrk 参数。

早期压测还发现 HTTP/2 的 `on_data` 回调取错请求参数，修复记录见
[HTTP/2 每请求状态](../../../issues/http-h2-ondata-user-arg.md)。

## 复现

```bash
cmake -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=20 -DX_TLS_BACKEND=openssl -DXPP_FIBER=ON \
  -DX_BUILD_BENCHMARKS=ON -DXPP_BUILD_BENCHMARKS=OFF \
  -DXBASE_BUILD_BENCHMARKS=OFF -DXBUF_BUILD_BENCHMARKS=OFF -DXJSON_BUILD_BENCHMARKS=OFF \
  -DX_BUILD_TESTS=OFF
cmake --build build-bench --target xpp_http_echo_server -j
./build-bench/libxpp/bench/xpp_http_echo_server 8080
```

另开终端运行 h2load。下列命令演示单轮预热、满载和限速请求。测量其他路由时，
把 URL 路径换为 `/echo?size=1024` 或用 `-d` 指定回显的请求体。每轮使用独立日志名。

```bash
h2load -t2 --h1 -c64 -m1 -n10000 -T5 -N8 http://127.0.0.1:8080/ping
h2load -t2 --h1 -c64 -m1 -n120000 -T5 -N8 --log-file=h1.tsv http://127.0.0.1:8080/ping
h2load -t2 --h1 -c64 -m1 -n120000 -T5 -N8 http://127.0.0.1:8080/ping
h2load -t2 --h1 -c64 -m1 -n64000 --rps=1000 -T5 -N8 --log-file=h1-64k.tsv http://127.0.0.1:8080/ping
h2load -t2 --h1 -c64 -m1 -n160000 --rps=2500 -T5 -N8 --log-file=h1-160k.tsv http://127.0.0.1:8080/ping
h2load -t2 --h1 -c64 -m1 -n480000 --rps=2500 -T5 -N8 --log-file=h1-long.tsv 'http://127.0.0.1:8080/echo?size=1024'
h2load -t2 --h1 -c64 -m1 -n480000 --rps=2500 -T5 -N8 'http://127.0.0.1:8080/echo?size=1024'
h2load -t2 --h1 -c8 -m8 -n120000 -T5 -N8 --log-file=h1-pipeline.tsv http://127.0.0.1:8080/ping
h2load -t2 -c8 -m8 -n10000 -T5 -N8 http://127.0.0.1:8080/ping
h2load -t2 -c8 -m8 -n120000 -T5 -N8 --log-file=h2.tsv 'http://127.0.0.1:8080/echo?size=1024'
h2load -t2 -c8 -m8 -n120000 -T5 -N8 'http://127.0.0.1:8080/echo?size=1024'
printf '%s' 'hello-world-payload-1234567890' > body.bin
h2load -t2 -c8 -m8 -n64000 --rps=8000 -T5 -N8 -d body.bin --log-file=h2-64k.tsv http://127.0.0.1:8080/echo
h2load -t2 -c8 -m8 -n160000 --rps=20000 -T5 -N8 -d body.bin --log-file=h2-160k.tsv http://127.0.0.1:8080/echo
```

Go 对照程序用 `go build -o /tmp/go_echo_server libxpp/bench/http/echo_server.go` 构建。
