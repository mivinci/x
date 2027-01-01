# 独立 QUIC 传输层与 HTTP/3 后端

2026-12-22 已确认先建设可独立使用的 `xquic` 和 `xpp::quic`，再把 HTTP/3 作为第一个上层协议。
第一阶段已实现 [QUIC v1 传输](../docs/libx/quic.md) 和 [C++ 异步接口](../docs/libxpp/quic.md)。
第二阶段已接入 [HTTP/3 服务端](../docs/libx/http/server.md#http3) 和 [客户端](../docs/libxpp/http/client.md#http3)，提供[同端口示例](../libxpp/examples/http3.cpp)。

## 依赖与边界

沿用[早期 HTTP/3 草案](../libx/x/http/TODO.md#http3-support)中复用路由和响应写入的思路。
QUIC 会话可独立承载自定义 ALPN、双向流和单向流。一个只用 QUIC 的回显程序应能单独链接
`xquic`，依赖中无需包含 HTTP 解析器或 nghttp3。

| 模块 | 负责的状态和操作 |
| --- | --- |
| `xquic` | 独立 C99 模块，与 `xnet`、`xrtc` 同级。用 ngtcp2 驱动 QUIC v1，用 ngtcp2_crypto_ossl 接入 TLS 1.3，持有端点、连接、流、计时器和重传缓冲。 |
| `xpp::quic` | 包装 C 句柄，提供连接与流的异步操作、资源所有权和取消语义。 |
| `xhttp` 服务端 | 在 `xquic` 上用 nghttp3 实现 H3 控制流、SETTINGS、QPACK、请求和响应，复用现有 HTTP 分派。 |
| `xhttp` 客户端 | 用 nghttp3 管理 HTTP 流，用 xquic 建立连接。重定向、取消、超时和连接池与 H1/H2 共用。 |
| `xpp::http` | 在 ServerBuilder 和 ClientBuilder 上选择协议。同一 Runtime 内的 worker 可以把请求转交给持有 H3 连接的循环。 |

`X_QUIC` 默认关闭。`X_HTTP3` 默认关闭，开启时需要 nghttp3 1.12 及以上版本和 TCP TLS 后端。服务端 H3 依赖 QUIC，QUIC 可单独开启。
CMake 对显式请求的功能做编译和链接探测，缺依赖时报告具体组件。常规 TCP/TLS 后端继续由
`X_TLS_BACKEND` 选择。首个 QUIC 后端单独探测 OpenSSL 与 ngtcp2 的适配库，复用证书、密钥、
信任根和验证策略，另建 QUIC TLS 会话。C 公开头只暴露项目类型，保留替换后端的空间。
`X_HTTP3` 同时启用客户端与服务端。运行时用 `xHttpClientSupportsHttp3()` 查询构建能力。

## 端点、连接与流

一个 Endpoint 绑定一个事件循环和一个 UDP socket。复用已有的
[UDP 收发路径](../libx/x/dns/dns_server.c)，保留本地、对端地址及数据报边界。
同一端点可以承载多个连接，按目标 Connection ID 查找连接。处理 Initial 时登记路由，
在 CID 轮换和退役时同步索引。限制半开连接、待接收连接和待接收流的数量。
只有完成握手、证书校验及 ALPN 协商的连接才能交付应用。

收包、发送和超时处理使用同一单调时钟。按 ngtcp2 给出的下一到期时间更新计时器，
由协议栈执行丢包恢复、拥塞控制和空闲超时。UDP 暂不可写时保留完整的待发数据报，
在可写事件上继续。每轮限制处理的数据报和字节数，在活跃连接及流之间轮转。
回调中关闭连接时，待当前分派退出后再释放其状态。单条连接进入关闭或排空阶段时，
端点仍为其他连接服务，最后一个使用者退出后再回收共享 socket。

### C++ 传输接口

| 类型 | 操作 | 返回或约定 |
| --- | --- | --- |
| `xpp::quic::Endpoint` | `connect()`、`incoming()` | 分别返回 `xpp::Promise<xpp::quic::Result<Connection>>` 和 `xpp::Stream<xpp::quic::Result<Connection>>`。 |
| `xpp::quic::Connection` | `open_bi()`、`open_uni()` | 等待对端授予开流额度，分别交付 `BiStream`、`SendStream`。 |
| `xpp::quic::Connection` | `incoming_bi()`、`incoming_uni()` | 用两条独立的异步序列交付对端发起的 `BiStream`、`RecvStream`。 |
| `xpp::quic::BiStream` | `read()`、`write()` | 同时具备读写能力，两个方向可独立推进。 |
| `xpp::quic::SendStream`、`RecvStream` | 分别提供 `write()`、`read()` | 返回 `xpp::Promise<xpp::io::Result<size_t>>`，允许短写或短读。 |

句柄按值移动，操作在所属循环上驱动。C++11 通过方法签名接入
[异步 I/O 工具](../libxpp/xpp/io/utils.h)，C++20 再验证 `AsyncReader`、`AsyncWriter`
和 `AsyncReadWriter`。连接和流的接收序列遵循 [Stream 契约](async-stream.md)，
同一序列允许一个挂起的 `next()`，一个字节流每个方向允许一个挂起操作。

- 超时或丢弃待定接收时撤销等待，已抵达的连接、流或字节留给下次读取。撤销待定写时解除
  对调用方缓冲的借用。写入一旦接收了字节就按实际数量完成，调用方可立即复用原缓冲。
- `finish()` 排在已接收的写入之后发送 FIN。对端先读完尾部字节，随后对非零长度的读返回
  `Ok(0)`。另一方向仍可发送。显式 `reset(code)` 终止发送，`stop(code)` 请求对端停止发送。
- 流重置只终止相应方向。连接失败使所有相关等待各完成一次。QUIC 层保留传输错误、应用
  错误码和对端关闭原因，读写映射为 `io::Error`，所属循环销毁沿用 `TaskCancelled`。

## 背压与数据所有权

1. **发送**。按流和连接同时限制待发送与已提交未确认的总字节数。原始指针写入先将接收的
   部分复制到自有存储，持有所有权的 `xpp::Bytes` 可转移给发送队列。`write()` 成功表示
   本地已接收。协议栈仍可能重传，收到对应 ACK 或协议栈释放该流后才能回收相关存储。
   达到上限时挂起写入，释放额度后唤醒，避免反复轮询。
2. **接收**。按应用实际消费的字节归还流与连接的窗口。H3 解析器消费的帧开销、
   QPACK 解阻后延迟消费的字节和应用读取的 DATA 分开记账，每个字节只归还一次。
   限制每流积压量，给控制流、QPACK 和其他请求预留连接额度。暂停一个 Body 时继续驱动 UDP。
3. **协议接口**。`xquic` 向上提供按流的接收、消费、可写、确认和终止通知。
   `xhttp` 将 nghttp3 输出中实际被 QUIC 接收的长度计入写偏移，包括单独的零字节 FIN。
   ACK 到来后再推进确认偏移，按 nghttp3 的释放通知回收响应体。共享同一块存储的字节
   只计一次预算。慢读端、丢包和重传均须服从总上限。

## HTTP/3 服务端

服务端入口沿用 [ServerBuilder](../libxpp/xpp/http/server.h)。调用方在已有的 `xpp::WaitScope` 中运行。

```cpp
xpp::http::Result<void> serve_https(xpp::net::TlsConfig tls, xpp::http::Router router) {
  auto server = xpp::http::Server::builder()
                    .bind("0.0.0.0", 443)
                    .tls(std::move(tls))
                    .http3(true)
                    .router(std::move(router))
                    .build();
  if (!server) return xpp::err(std::move(server).unwrap_err());
  return server.unwrap().serve().await();
}
```

- `build()` 检查 TLS、证书和后端能力。`serve()` 在同一地址和端口号上启动 TCP H1/H2
  与 UDP H3。端口为 0 时先取 TCP 实际端口，再用它绑定 UDP。任一步失败回收已建资源，
  返回明确错误。两个监听器都就绪后才在 HTTPS 的 H1/H2 响应中发布带实际端口的
  `Alt-Svc: h3=":443"`。已有 `serve(TcpListener, ...)` 路径继续只接管传入的 TCP 监听器。
- 在 [xHttpConn 与 xHttpStream](../libx/x/http/server_private.h) 中显式记录协议，流编号
  扩至能容纳 62 位的类型。替换 [server.c](../libx/x/http/server.c) 中按编号 0 识别 H1 的
  分支，覆盖首个 H3 请求流 0。H2 在调用 nghttp2 的边界检查编号范围。
- 复用 `xHttpProto` 的请求分派与响应操作，给 H3 独立的流事件入口和可写条件。TCP 连接
  持有字节流 transport，H3 连接引用 QUIC 会话。每个 H3 会话预留控制流和两条 QPACK
  单向流。共享 Router、中间件、Body、ResponseWriter、头部大小限制和取消处理。
- `shutdown()` 停止接收新连接和发布 Alt-Svc，向 H3 会话发送 GOAWAY，继续为在途请求
  处理数据报与定时器。排空结束或达到关闭期限后清理剩余会话，最后完成 `serve()`。

## HTTP 客户端

[xHttpVersion](../libx/x/http/client.h)、[连接池](../libx/x/http/client_pool.c)
和 [ClientBuilder](../libxpp/xpp/http/client.h) 均遵循请求级配置优先于客户端默认值的规则。

| 策略 | 行为 |
| --- | --- |
| `.http3()` | HTTPS 优先尝试 QUIC，允许回退到 H2 或 H1。缺少 H3 能力或代理只支持 TCP 时使用 TCP。证书校验失败直接返回错误。 |
| `.http3_only()` | 每一跳都要求 HTTPS 和 H3。缺少能力、代理无法承载 QUIC、重定向降级或协商失败时返回错误。 |

严格模式只从池中选择 H3 连接。优先模式允许 QUIC 和 TCP 竞争建连，只有胜出的
连接会读取上传源和发送请求。连接额度只剩一个时顺序尝试，避免突破连接上限。

## 验收范围

1. **独立 QUIC**。先跑真实客户端与服务端握手和自定义 ALPN 回显。验证不受信证书、
   主机名错误、ALPN 不匹配、同端点多连接、双向与单向流、FIN、重置和空闲超时。
2. **异步封装**。在首次轮询、唤醒后再次轮询前、短读写期间取消或超时，验证重试的字节
   顺序与资源释放。用可控丢包、重排、延迟 ACK 和停读测量峰值缓冲，验证其他流仍有进展。
3. **H3 服务端**。用支持 H3 的 curl 严格模式和浏览器验证实际协议、Alt-Svc 发现、
   相同路由的 H1/H2/H3 并发访问、流式上传下载、请求取消、端口冲突回滚和优雅停机。
4. **客户端与发布**。验证优先与严格策略及关闭 `X_HTTP3` 时的行为。覆盖 macOS、Linux、
   C++11、C++20、ASan、TSan，回归关闭新功能时的 OpenSSL 和 mbedTLS 构建。
   提供独立 QUIC 回显、同端口 HTTPS 示例与接口手册。

QUIC 已验证自定义 ALPN、多流回显、双向证书认证，以及与 aioquic 客户端和服务端的互通。
UDP 代理覆盖了首包丢失、周期性丢包、重排与延迟。aioquic 对端启用 20 毫秒 ACK 定时器时，
双向互通均验证了负载内容、FIN 和发送缓冲上限。
HTTP/3 已用 curl 和 aioquic 验证流式传输、并发请求和取消，并在 Edge 上验证从 H2 通过 Alt-Svc 切换到 H3。服务端保留独立的原始 QUIC 对端测试，覆盖首个请求流 0、QPACK 解阻、背压和 GOAWAY。

### WebTransport

2026-12-29 已接入 [WebTransport](../docs/libxpp/webtransport.md) 的浏览器 draft02 协商、
可靠流与 HTTP Datagrams。原生客户端独占 QUIC 连接，服务端允许普通 HTTP 请求与一个
活动会话共存。见[跨语言对照和丢包验收](../libxpp/bench/webtransport/README.md)。
小窗口多连接吞吐、单向流和 P99.9 的复测条件见[性能待办](webtransport-performance-gaps.md)。

## 后续触发条件

当应用确有低延迟恢复需求并定义了重放策略时再评估 0-RTT。有网络切换需求时评估主动迁移，
当目标浏览器和所用 QUIC 后端均提供 `RESET_STREAM_AT` 时，增加 `webtransport-h3`
协商与跨版本互通测试。出现同一连接需要多个并发会话的实际调用方时，再增加会话表、
逐会话流量配额和独立排空测试。
[原生 HTTP 客户端](native-http-client.md)记录了多线程连接复用、流控和协议回退的验证结果。

QUIC 传输、TLS 与丢包恢复见 RFC 9000、9001、9002。HTTP/3、QPACK 与
Alt-Svc 见 RFC 9114、9204、7838。
