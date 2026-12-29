# gRPC 互通与压测

[echo.proto](echo.proto) 声明一元调用 `Unary`、服务端流 `Expand`、客户端流 `Collect`
和双向流 `Chat`。三个服务端都接收端口、worker 数两个参数。端口设为 0 时，服务端
绑定本机空闲端口，就绪后打印地址。XPP 接口和支持的 proto3 类型见[使用手册](../../../docs/libxpp/grpc.md)。

## 构建

从仓库根目录执行。XPP 生成器需要 `protoc` 和装有 `protobuf` 的 Python 3。
下列命令使用 Python 3.9 以上版本，系统需有 `protoc`、Go 和 Rust。
`XPP_BUILD_GRPC_INTEROP` 默认关闭。普通库构建只需要已有的 HTTP/2 依赖。

```sh
python3 -m venv build-grpc/env
. build-grpc/env/bin/activate
python3 -m pip install protobuf==6.33.6
cmake -S . -B build-grpc -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=20 -DX_BUILD_STATIC=ON -DX_BUILD_TESTS=OFF \
  -DX_TLS_BACKEND=openssl -DX_TRACING=OFF -DXPP_ENABLE_EXCEPTIONS=OFF \
  -DXPP_BUILD_GRPC_INTEROP=ON
cmake --build build-grpc --target xpp_grpc_echo_server xpp_grpc_echo_client -j 4

go install google.golang.org/protobuf/cmd/protoc-gen-go@v1.36.12
go install google.golang.org/grpc/cmd/protoc-gen-go-grpc@v1.6.2
export PATH="$(go env GOPATH)/bin:$PATH"
libxpp/bench/grpc/go/generate.sh
export CGO_ENABLED=0
go -C libxpp/bench/grpc/go build -trimpath -ldflags='-s -w' -mod=readonly -o "$PWD/build-grpc/server-go" ./server
go -C libxpp/bench/grpc/go build -trimpath -ldflags='-s -w' -mod=readonly -o "$PWD/build-grpc/client-go" ./client
cargo build --release --locked --manifest-path libxpp/bench/grpc/tonic/Cargo.toml --target-dir build-grpc/rust
```

测量主文件体积时，macOS 在配置时另传 `-DCMAKE_EXE_LINKER_FLAGS=-Wl,-dead_strip`。
Linux 使用 `-DCMAKE_C_FLAGS="-ffunction-sections -fdata-sections"`、
`-DCMAKE_CXX_FLAGS="-ffunction-sections -fdata-sections"` 和
`-DCMAKE_EXE_LINKER_FLAGS=-Wl,--gc-sections`。在三个服务端可执行文件的副本上
统一执行 macOS 的 `strip -x` 和临时签名，或 Linux 的 `strip --strip-all`，
再将相应路径传给比较脚本。

## 复测

```sh
python3 -B libxpp/bench/grpc/compare.py \
  --xpp build-grpc/libxpp/bench/grpc/xpp_grpc_echo_server \
  --xpp-client build-grpc/libxpp/bench/grpc/xpp_grpc_echo_client \
  --go build-grpc/server-go --client build-grpc/client-go \
  --tonic build-grpc/rust/release/xpp-tonic-echo-server \
  --workers 1,4 --repeat 9 --requests 32768 --large-requests 8192 \
  > build-grpc/results.jsonl
```

- 加 `--check-only` 只跑互通。两个客户端分别访问三个服务端，在 1 和 4 个 worker 下
  共 12 组。用例覆盖四种 RPC、空流、128 KiB 消息、文本与二进制元数据、错误状态、
  截止时间、取消和连接复用。双向流在上传半关闭前逐条确认应答。
  两个客户端仅在指定 tonic 服务端时额外接受它的计时器先到导致的
  `Cancelled` 和确切消息 `Timeout expired`。
- 也可在启用 `XPP_BUILD_TESTS` 和 `XPP_BUILD_GRPC_INTEROP` 的 Unix 构建中运行
  `ctest --test-dir build -R '^xpp_(grpc_loopback|protoc_gen_test)$' --output-on-failure --no-tests=error`。
  这两项使用生成的 XPP 客户端和服务端，另验证生成代码的 C++11 无异常编译与 Protobuf 互通。
- 计时只测 `Unary` 回显，均为同机 HTTP/2 明文长连接。统一的 grpc-go 客户端使用
  `GOMAXPROCS=4`，每个并发槽先完成一次预热，然后同步开始，在收到应答后发下一次。
  每个请求包含一条消息，每轮验证实际连接数、递增序号和全部数据字节。
  表中的字节数为 `Packet.data` 的长度。计时包含客户端编解码、网络和应答校验。
- 每轮分别启动三个独立的服务端进程，轮换先后顺序。每种实现各占首、中、末位三次。
  XPP 使用 `xpp::Runtime::builder().workers(workers).build()`，Go 用 `GOMAXPROCS`，tonic 用 Tokio 的
  `worker_threads`。调度交给系统，客户端与服务端共享主机。单条 HTTP/2 连接
  由一个 XPP 事件循环持有。吞吐也受共同客户端和回环链路影响。

## 2026-12-29 实测

Apple M4，10 核，16 GiB。macOS 27.0.1 arm64 使用 Apple Clang 21.0.0。
同一台机器上的 Linux 6.1 arm64 虚拟机使用 QEMU HVF、8 vCPU、4,992 MiB 和
GCC 16.2.0。两套测量依次进行。XPP 为 C++20、`-O3 -DNDEBUG -fno-exceptions`、
静态 libx、关闭追踪。Go 1.27.3、grpc-go 1.86.0。Rust 1.96.0、Tokio 1.55.1、
tonic 0.14.11、prost 0.14.6。三端使用同一份 schema，protoc 30.2。

每个平台 216 轮，5,750,784 次计时请求和 5,238 次预热，错误均为 0。
每个数字分别取 9 轮中位数。每轮 64 B 负载发 32,768 次，64 KiB 发 8,192 次。
延迟先在每轮的实际请求中按最近秩计算分位数，再取各轮分位数的中位数。

### 吞吐和 P99

每格为每秒请求数 / P99 微秒。括号内为 XPP 吞吐相对该列的差异，
按 `100 × (XPP / 对照值 − 1)` 计算。连接后的数字为每条连接上的最大并发数。

| 平台 | worker | 连接 × 并发 | 数据 | XPP | Go · grpc-go | Tokio · tonic |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| macOS | 1 | 1 × 1 | 64 B | 32,062 / 44.2 | 31,015 / 52.5 (+3.4%) | 31,304 / 48.0 (+2.4%) |
| macOS | 1 | 1 × 32 | 64 B | 190,541 / 383.9 | 175,766 / 423.6 (+8.4%) | 185,880 / 411.2 (+2.5%) |
| macOS | 1 | 8 × 4 | 64 B | 172,577 / 458.9 | 155,383 / 549.6 (+11.1%) | 163,217 / 537.5 (+5.7%) |
| macOS | 1 | 8 × 4 | 64 KiB | 29,746 / 1,768.2 | 19,348 / 3,584.8 (+53.7%) | 35,942 / 2,147.5 (-17.2%) |
| macOS | 4 | 1 × 1 | 64 B | 31,969 / 44.8 | 29,719 / 52.7 (+7.6%) | 31,386 / 47.8 (+1.9%) |
| macOS | 4 | 1 × 32 | 64 B | 188,699 / 385.0 | 198,028 / 405.8 (-4.7%) | 122,034 / 493.5 (+54.6%) |
| macOS | 4 | 8 × 4 | 64 B | 191,326 / 487.1 | 202,187 / 500.6 (-5.4%) | 179,532 / 502.9 (+6.6%) |
| macOS | 4 | 8 × 4 | 64 KiB | 34,817 / 1,662.2 | 25,613 / 3,129.0 (+35.9%) | 40,470 / 1,907.0 (-14.0%) |
| Linux VM | 1 | 1 × 1 | 64 B | 23,805 / 54.2 | 20,228 / 65.0 (+17.7%) | 23,944 / 53.9 (-0.6%) |
| Linux VM | 1 | 1 × 32 | 64 B | 159,113 / 529.5 | 150,310 / 527.5 (+5.9%) | 174,673 / 537.4 (-8.9%) |
| Linux VM | 1 | 8 × 4 | 64 B | 146,201 / 550.8 | 142,459 / 584.3 (+2.6%) | 155,980 / 597.3 (-6.3%) |
| Linux VM | 1 | 8 × 4 | 64 KiB | 27,154 / 1,875.8 | 19,088 / 3,743.0 (+42.3%) | 38,657 / 2,165.8 (-29.8%) |
| Linux VM | 4 | 1 × 1 | 64 B | 24,892 / 53.0 | 18,592 / 70.3 (+33.9%) | 24,224 / 53.5 (+2.8%) |
| Linux VM | 4 | 1 × 32 | 64 B | 159,053 / 525.4 | 167,175 / 535.8 (-4.9%) | 144,044 / 542.7 (+10.4%) |
| Linux VM | 4 | 8 × 4 | 64 B | 235,976 / 527.1 | 191,354 / 607.1 (+23.3%) | 223,014 / 554.0 (+5.8%) |
| Linux VM | 4 | 8 × 4 | 64 KiB | 40,301 / 1,899.8 | 25,722 / 3,404.1 (+56.7%) | 45,904 / 2,061.4 (-12.2%) |

### 服务端资源占用

每格为进程 CPU 秒 / 峰值 RSS（MiB）。CPU 用 `wait4` 汇总用户态与内核态时间，
覆盖启动、预热、请求和退出。macOS 取 `ru_maxrss`，Linux 在请求结束后、发出
终止信号前读取服务端进程的 `VmHWM`。

| 平台 | worker | 连接 × 并发 | 数据 | XPP | Go · grpc-go | Tokio · tonic |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| macOS | 1 | 1 × 1 | 64 B | 0.471 / 3.05 | 0.626 / 19.09 | 0.572 / 3.45 |
| macOS | 1 | 1 × 32 | 64 B | 0.165 / 3.22 | 0.178 / 19.09 | 0.171 / 3.53 |
| macOS | 1 | 8 × 4 | 64 B | 0.183 / 3.36 | 0.208 / 19.05 | 0.195 / 3.95 |
| macOS | 1 | 8 × 4 | 64 KiB | 0.279 / 8.45 | 0.433 / 78.45 | 0.231 / 8.53 |
| macOS | 4 | 1 × 1 | 64 B | 0.476 / 3.16 | 0.866 / 20.59 | 0.570 / 3.53 |
| macOS | 4 | 1 × 32 | 64 B | 0.167 / 3.33 | 0.358 / 20.94 | 0.562 / 4.03 |
| macOS | 4 | 8 × 4 | 64 B | 0.524 / 3.64 | 0.491 / 21.17 | 0.559 / 4.09 |
| macOS | 4 | 8 × 4 | 64 KiB | 0.796 / 9.25 | 1.154 / 63.56 | 0.706 / 8.75 |
| Linux VM | 1 | 1 × 1 | 64 B | 0.567 / 5.75 | 0.741 / 15.93 | 0.563 / 4.16 |
| Linux VM | 1 | 1 × 32 | 64 B | 0.191 / 5.75 | 0.194 / 16.01 | 0.173 / 4.16 |
| Linux VM | 1 | 8 × 4 | 64 B | 0.212 / 5.75 | 0.223 / 16.07 | 0.197 / 4.16 |
| Linux VM | 1 | 8 × 4 | 64 KiB | 0.303 / 9.75 | 0.435 / 74.14 | 0.214 / 6.75 |
| Linux VM | 4 | 1 × 1 | 64 B | 0.542 / 13.74 | 1.149 / 17.63 | 0.553 / 10.16 |
| Linux VM | 4 | 1 × 32 | 64 B | 0.191 / 11.75 | 0.304 / 18.03 | 0.317 / 10.15 |
| Linux VM | 4 | 8 × 4 | 64 B | 0.279 / 11.75 | 0.343 / 17.95 | 0.311 / 10.16 |
| Linux VM | 4 | 8 × 4 | 64 KiB | 0.547 / 13.75 | 0.922 / 56.35 | 0.485 / 10.15 |

### 其余延迟分位数

每格为 P50 / P95 / P99.9，单位均为微秒。逐轮 JSONL 还保留计时用时、预热次数、
错误数、实际连接数和二进制大小。

| 平台 | worker | 连接 × 并发 | 数据 | XPP | Go · grpc-go | Tokio · tonic |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| macOS | 1 | 1 × 1 | 64 B | 30.6 / 37.4 / 107.9 | 31.7 / 38.8 / 133.9 | 31.5 / 38.5 / 105.2 |
| macOS | 1 | 1 × 32 | 64 B | 157.7 / 275.9 / 470.8 | 167.1 / 334.9 / 532.9 | 164.4 / 293.6 / 486.6 |
| macOS | 1 | 8 × 4 | 64 B | 168.8 / 354.4 / 539.3 | 183.3 / 431.4 / 740.1 | 184.2 / 399.9 / 638.1 |
| macOS | 1 | 8 × 4 | 64 KiB | 1,035.5 / 1,466.2 / 2,137.3 | 1,644.6 / 2,725.7 / 4,383.6 | 872.4 / 1,578.6 / 2,595.0 |
| macOS | 4 | 1 × 1 | 64 B | 30.8 / 37.6 / 105.3 | 32.8 / 40.9 / 126.4 | 31.4 / 38.5 / 104.4 |
| macOS | 4 | 1 × 32 | 64 B | 159.3 / 277.8 / 474.1 | 148.3 / 298.0 / 518.4 | 259.6 / 397.4 / 602.4 |
| macOS | 4 | 8 × 4 | 64 B | 144.9 / 358.8 / 588.6 | 130.0 / 392.2 / 684.0 | 160.4 / 379.7 / 601.4 |
| macOS | 4 | 8 × 4 | 64 KiB | 892.8 / 1,387.9 / 2,035.2 | 1,137.5 / 2,409.3 / 4,012.4 | 748.3 / 1,454.2 / 2,524.0 |
| Linux VM | 1 | 1 × 1 | 64 B | 41.1 / 50.1 / 130.8 | 48.6 / 58.5 / 144.1 | 41.0 / 49.3 / 125.6 |
| Linux VM | 1 | 1 × 32 | 64 B | 187.7 / 347.2 / 625.1 | 192.7 / 415.8 / 630.8 | 169.7 / 352.3 / 633.8 |
| Linux VM | 1 | 8 × 4 | 64 B | 202.0 / 403.6 / 656.3 | 198.4 / 474.9 / 730.0 | 190.9 / 428.9 / 722.7 |
| Linux VM | 1 | 8 × 4 | 64 KiB | 1,147.4 / 1,560.3 / 2,239.2 | 1,659.3 / 2,794.2 / 4,528.1 | 802.6 / 1,575.0 / 2,651.3 |
| Linux VM | 4 | 1 × 1 | 64 B | 40.1 / 48.5 / 134.1 | 53.6 / 62.9 / 157.3 | 40.5 / 48.5 / 129.0 |
| Linux VM | 4 | 1 × 32 | 64 B | 188.6 / 346.0 / 628.6 | 172.6 / 374.1 / 679.1 | 216.3 / 374.8 / 723.8 |
| Linux VM | 4 | 8 × 4 | 64 B | 111.5 / 379.8 / 663.0 | 135.8 / 459.2 / 795.8 | 118.8 / 395.8 / 736.3 |
| Linux VM | 4 | 8 × 4 | 64 KiB | 739.0 / 1,387.0 / 2,894.4 | 1,113.2 / 2,462.7 / 4,861.7 | 618.6 / 1,426.5 / 3,880.0 |

### 服务端主文件体积

| 平台 | XPP | Go · grpc-go | Tokio · tonic |
| --- | ---: | ---: | ---: |
| macOS | 562,624 B | 10,472,688 B | 2,086,896 B |
| Linux VM | 725,064 B | 10,154,104 B | 2,038,456 B |

表中只计算剥离符号后的可执行主文件。XPP 动态链接 llhttp、nghttp2、zlib、
OpenSSL 和 C++ 标准库，macOS 还链接 usrsctp。Go 使用 `CGO_ENABLED=0`，
Linux 的 Go 主文件没有动态依赖。tonic 的运行时和 Protobuf 已链接进可执行文件。
完整部署大小还取决于目标机器已有的共享库。
