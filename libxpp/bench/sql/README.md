# PostgreSQL 客户端压测

用一个本地 PostgreSQL 实例比较 XPP、Go、Rust Tokio 和直接调用 libpq。
应用接口和超时语义见 [SQL 手册](../../../docs/libxpp/sql.md)。

## 构建

从仓库根目录运行。CMake 需要 libpq 的开发包和 Google Benchmark。
16 行分块需要 libpq 17 或更高版本。

```sh
cmake -S . -B build-sql -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=11 -DCMAKE_CXX_EXTENSIONS=OFF -DX_BUILD_STATIC=ON \
  -DX_BUILD_TESTS=OFF -DX_SQL_POSTGRES=ON -DXPP_BUILD_BENCHMARKS=ON \
  -DX_TRACING=OFF -DXPP_ENABLE_EXCEPTIONS=OFF
cmake --build build-sql --target xpp_sql_bench xpp_sql_libpq_bench -j 4
go -C libxpp/bench/sql/go build -mod=readonly -trimpath -buildvcs=false \
  -ldflags='-s -w' -o ../../../../build-sql/xpp-sql-go .
cargo build --release --locked --manifest-path libxpp/bench/sql/rust/Cargo.toml \
  --target-dir build-sql/rust
```

## 复测

用环境变量 `XPP_SQL_BENCH_URL` 指定测试库，如 `postgresql://localhost/xpp_test`。
客户端使用回环 TCP 和明文连接。语句只计算整数，运行时无需创建表。
`compare.py` 使用 Python 3.9+ 的 `wait4` 分别统计每个客户端进程的资源消耗。

```bash
clients=(--xpp build-sql/libxpp/bench/xpp_sql_bench
         --libpq build-sql/libxpp/bench/xpp_sql_libpq_bench)
timing=("${clients[@]}" --go build-sql/xpp-sql-go
        --tokio build-sql/rust/release/xpp-sql-tokio --workers 1,2,4 --repeat 12)

python3 libxpp/bench/sql/compare.py "${timing[@]}" \
  --rows 1 --requests 8192 --warmup 256 > build-sql/single.jsonl
python3 libxpp/bench/sql/compare.py "${timing[@]}" \
  --rows 64 --requests 2048 --warmup 128 > build-sql/stream.jsonl
python3 libxpp/bench/sql/compare.py "${timing[@]}" \
  --rows 64 --prefetch 16 --requests 2048 --warmup 128 > build-sql/batch.jsonl
```

- 各客户端串行运行，每轮轮换首个客户端。每个 worker 对应一条独占连接，
  每条连接同时只有一条在途查询，每次提交一条预编译语句。XPP 固定到各自的
  executor，Go 设置 `GOMAXPROCS`，Tokio 设置 worker 数，直接调用 libpq 每条连接一个线程。
  这些参数限制客户端并发度，数据库进程与客户端共享主机。
- 单行用 `SELECT CAST($1 AS BIGINT) + 1 AS n`，分别调用 `fetch_one`、`QueryRow`、
  `query_one` 和 `PQexecPrepared`。64 行用 `generate_series(1, 64)` 并按序返回，
  分别使用 `fetch().fold()`、`Query` 与 `Rows.Next`、`query_raw` 和 `PQgetResult`。
  两条原生路径使用 libpq 的文本整数格式。Go 和 Tokio 使用其驱动的原生编码。
- `--prefetch` 是两条 libpq 路径每个原生结果最多包含的行数。默认逐行返回，
  16 行一批时 XPP 调用 `prefetch_rows(16)`，两条路径都启用 `PQsetChunkedRowsMode`。
  Go 和 Tokio 的设置保持各自驱动默认值，每个场景都重新测量。
- `--requests` 和 `--warmup` 均为每条连接的查询次数。预热之后一起起跑，按最后一条
  已校验响应计算总耗时。延迟覆盖一次查询的绑定、传输、解码和校验，流式查询读到
  EOF 才结束。每个值都要等于从零开始的查询序号加从一开始的行号。
  脚本再校验查询数、行数、校验和、耗时和分位数顺序。
- CPU 使用客户端进程从启动到退出的用户态与内核态时间之和，除以含预热的查询总数。
  峰值 RSS 包含运行时、动态库和延迟样本。连接池排队、数据库服务器 CPU 和真实表访问
  在本次测量范围之外。

### 单独测量分配

在 macOS 上复用 [HTTP 分配计数器](../http/allocations.c)，单独运行 XPP 与原生 libpq。
记录进程生命周期内成功的分配调用与申请字节数，除以含预热的查询数。
其中包含 libpq、连接初始化和样本缓冲区，单次申请字节累加值可以大于峰值驻留内存。

```bash
cc -std=c99 -O2 -dynamiclib libxpp/bench/http/allocations.c -o build-sql/allocations.dylib
alloc=("${clients[@]}" --alloc-dylib build-sql/allocations.dylib --workers 1,2,4 --repeat 4)
python3 libxpp/bench/sql/compare.py "${alloc[@]}" \
  --rows 1 --requests 8192 --warmup 256 > build-sql/alloc-single.jsonl
python3 libxpp/bench/sql/compare.py "${alloc[@]}" \
  --rows 64 --requests 2048 --warmup 128 > build-sql/alloc-stream.jsonl
python3 libxpp/bench/sql/compare.py "${alloc[@]}" \
  --rows 64 --prefetch 16 --requests 2048 --warmup 128 > build-sql/alloc-batch.jsonl
```

## 2026-12-30 实测

Apple M4，10 核，16 GiB，macOS 27.0.1 arm64，PostgreSQL 与 libpq 17.12。
Apple Clang 21，C++11，`-O3 -DNDEBUG -fno-exceptions`，静态 libx，
关闭 Tracing。Go 1.27.3，`database/sql` 与 pgx 5.7.6。Rust 1.96.0，
Tokio 1.54.1，tokio-postgres 0.7.15，Release。计时各 12 轮，分配各 4 轮，
以下为各指标的逐轮中位数。每轮分位数由所有连接的查询样本合并后按最近秩计算。

4 worker 时，XPP 将 64 行查询的预取量从 1 调至 16，吞吐从 68,268 提至
84,900 查询/秒，P99 从 110.19 降至 95.58 µs。每次查询的分配次数从 206.29
降至 26.29。该延迟覆盖整批读取，单行优先交付的场景仍需单独衡量首行等待。

### 单行

| worker | 客户端 | 查询/秒 ↑ | P50 µs ↓ | P95 µs ↓ | P99 µs ↓ | CPU µs/查询 ↓ | 峰值 RSS MiB ↓ |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | XPP | 60590 | 15.04 | 20.46 | 22.48 | 8.47 | 17.30 |
| 1 | Go | 50999 | 19.40 | 22.98 | 25.38 | 11.83 | 17.62 |
| 1 | Tokio | 60761 | 16.48 | 19.81 | 26.38 | 7.31 | 6.72 |
| 1 | libpq | 59544 | 16.90 | 18.60 | 21.06 | 7.39 | 16.98 |
| 2 | XPP | 96235 | 20.73 | 24.83 | 27.17 | 10.18 | 17.70 |
| 2 | Go | 93045 | 20.75 | 28.96 | 36.94 | 12.71 | 18.20 |
| 2 | Tokio | 103478 | 19.04 | 24.83 | 29.29 | 7.09 | 7.02 |
| 2 | libpq | 104111 | 18.98 | 23.83 | 26.54 | 7.27 | 17.34 |
| 4 | XPP | 137973 | 24.31 | 53.83 | 70.88 | 13.66 | 18.02 |
| 4 | Go | 123051 | 28.56 | 57.54 | 73.31 | 15.75 | 19.38 |
| 4 | Tokio | 144095 | 24.73 | 48.08 | 60.83 | 8.30 | 7.66 |
| 4 | libpq | 159045 | 21.92 | 44.65 | 58.06 | 8.72 | 17.77 |

### 64 行 · 逐行

| worker | 客户端 | 查询/秒 ↑ | P50 µs ↓ | P95 µs ↓ | P99 µs ↓ | CPU µs/查询 ↓ | 峰值 RSS MiB ↓ |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | XPP | 24693 | 40.06 | 46.17 | 49.19 | 24.58 | 17.31 |
| 1 | Go | 26435 | 37.71 | 41.90 | 45.17 | 22.18 | 17.04 |
| 1 | Tokio | 31653 | 30.67 | 38.35 | 44.50 | 14.41 | 6.48 |
| 1 | libpq | 31024 | 30.27 | 38.90 | 43.42 | 18.14 | 16.91 |
| 2 | XPP | 40827 | 47.31 | 63.19 | 68.13 | 28.00 | 17.59 |
| 2 | Go | 51909 | 38.06 | 46.65 | 53.77 | 20.14 | 17.98 |
| 2 | Tokio | 50154 | 39.10 | 45.06 | 54.65 | 13.84 | 6.66 |
| 2 | libpq | 48085 | 40.77 | 48.98 | 57.67 | 19.90 | 17.27 |
| 4 | XPP | 68268 | 55.21 | 90.19 | 110.19 | 30.26 | 18.11 |
| 4 | Go | 76826 | 45.85 | 88.23 | 111.40 | 23.92 | 19.04 |
| 4 | Tokio | 82219 | 45.37 | 74.98 | 89.85 | 15.43 | 7.02 |
| 4 | libpq | 83667 | 43.67 | 71.08 | 87.17 | 19.75 | 17.88 |

### 64 行 · 16 行一批

| worker | 客户端 | 查询/秒 ↑ | P50 µs ↓ | P95 µs ↓ | P99 µs ↓ | CPU µs/查询 ↓ | 峰值 RSS MiB ↓ |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | XPP | 29132 | 34.46 | 40.77 | 43.75 | 18.91 | 17.30 |
| 1 | Go | 26253 | 37.90 | 41.88 | 44.52 | 22.27 | 16.83 |
| 1 | Tokio | 31966 | 30.69 | 36.79 | 43.81 | 14.21 | 6.48 |
| 1 | libpq | 34451 | 28.83 | 33.08 | 36.60 | 13.26 | 16.87 |
| 2 | XPP | 49220 | 40.25 | 44.92 | 47.54 | 18.78 | 17.58 |
| 2 | Go | 51625 | 38.25 | 47.06 | 55.04 | 20.19 | 17.92 |
| 2 | Tokio | 49912 | 39.56 | 45.60 | 55.15 | 13.99 | 6.64 |
| 2 | libpq | 56428 | 35.23 | 39.40 | 41.81 | 13.08 | 17.20 |
| 4 | XPP | 84900 | 41.29 | 75.58 | 95.58 | 19.88 | 17.83 |
| 4 | Go | 76241 | 46.00 | 88.69 | 112.56 | 23.93 | 19.21 |
| 4 | Tokio | 81116 | 45.79 | 76.85 | 91.06 | 15.85 | 7.01 |
| 4 | libpq | 97037 | 36.02 | 64.35 | 80.19 | 13.47 | 17.57 |

### 原生客户端分配

| 场景 | worker | XPP 次/查询 | libpq 次/查询 | XPP 字节/查询 | libpq 字节/查询 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 单行 | 1 | 12.08 | 5.06 | 6481 | 3490 |
| 单行 | 2 | 11.60 | 4.60 | 6444 | 3455 |
| 单行 | 4 | 11.36 | 4.37 | 6426 | 3438 |
| 64 行 · 逐行 | 1 | 209.06 | 202.01 | 214334 | 213458 |
| 64 行 · 逐行 | 2 | 207.22 | 200.23 | 214192 | 213323 |
| 64 行 · 逐行 | 4 | 206.29 | 199.32 | 214121 | 213255 |
| 64 行 · 16 行一批 | 1 | 29.06 | 22.01 | 17054 | 16178 |
| 64 行 · 16 行一批 | 2 | 27.22 | 20.23 | 16912 | 16043 |
| 64 行 · 16 行一批 | 4 | 26.29 | 19.32 | 16841 | 15975 |
