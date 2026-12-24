# 多个 HTTP worker 首次创建 TLS 上下文时的 TSan 报告

2026-12-23 已在 [xnet 的 OpenSSL 后端](../libx/x/net/tls_openssl.c)处理。

## 复现

Linux arm64 上用 GCC 14 的 TSan 运行多 worker HTTPS 测试，两个线程从
`xHttpServerSetTls` 进入 `SSL_CTX_new`。TSan 报告系统 libcrypto 内部的
`memcpy` 与 `memcmp` 访问了同一地址。系统 OpenSSL 3.6.5 的库本身没有
TSan 插桩，报告只能确认这组调用和复现条件。

独立程序仅链接 OpenSSL，每次启动四个线程，经同一个屏障同时创建服务端
上下文。每组启动 60 个新进程，得到以下结果。

| 首次并发调用前的操作 | 并发调用 | 出现 TSan 报告的进程 |
| --- | --- | ---: |
| 无 | 创建和释放空上下文 | 16 |
| 无 | 创建上下文并加载证书和私钥 | 16 |
| 调用 `OPENSSL_init_ssl` 加载配置和错误字符串 | 加载证书、私钥并创建 SSL 对象 | 5 |
| 先创建并释放一个空的服务端、客户端或通用上下文 | 加载证书、私钥并创建 SSL 对象 | 各 0 |

## 处理和验证

`xTlsCtxCreate` 仅在还没有成功创建过上下文时加锁。第一个成功的
`SSL_CTX_new` 发布就绪标记，失败时允许下一次调用重试。后续创建、加载证书
和各连接的握手都可并发执行。

在 Linux TSan 构建中用独立进程重复执行下列命令。每次启动才会走到首次调用。

```sh
TSAN_OPTIONS=halt_on_error=1 build-tsan/libxpp/xpp/net_tls_test \
  --gtest_filter=TlsContextTest.ConcurrentFirstUse
TSAN_OPTIONS=halt_on_error=1 build-tsan/libxpp/xpp/http_serve_workers_test \
  --gtest_filter='*Https*:*WebSocket*'
```

前者每次并发创建四个上下文，连续通过 120 次。后者最初连续通过 32 次，
扩大复测时又观察到一次不同的并发交错。

## 同进程客户端的启动顺序

一次完整的 Linux TSan 测试通过后，单独重复运行 HTTPS 联调时，系统 libcrypto
再次报告同一地址上的 `memcpy` 和 `memcmp`。这次写来自服务端 worker 的
`xHttpServerSetTls`，读来自主线程的 `curl_multi_socket_action`。libcurl
自行创建 TLS 上下文，绕过了 xnet 对首次创建的同步。TCP 端口绑定成功时，
worker 仍可能在加载 TLS 配置。

[HTTPS 联调测试](../libxpp/xpp/http/serve_workers_test.cpp) 通过
`ServeOptions::on_ready` 等待所有 worker 初始化完毕，再启动同进程的
libcurl 客户端。仍然逐个核对 HTTP/1.1、HTTP/2、连接复用与所属线程。
独立的上下文测试让四个线程同时开始。这个就绪通知只约束本服务和等候通知
的客户端，进程内其他直接使用 OpenSSL 的组件有各自的初始化顺序。

调整后在同一 Linux TSan 构建中，132 个 CTest 目标全部通过。继续用上面
两条命令各自启动新进程，四线程上下文测试通过 120 次，HTTPS 和 WebSocket
联调通过 160 次。运行时开启 `halt_on_error=1`。
