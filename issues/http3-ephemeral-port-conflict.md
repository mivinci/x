# HTTP/3 自动端口偶发绑定失败

2026-12-24 已修复。在 macOS 并行运行多线程客户端测试时，服务端偶尔在启动阶段返回
`xErrno_SysError`。记录两次绑定的地址和错误码后，发现 TCP 自动选择的端口已被另一个
UDP 套接字占用，后续 QUIC 绑定返回 `EADDRINUSE`。

## 处理方式

[QUIC 端点](../libx/x/quic/endpoint.c)在回收失败的绑定时保留原始 `errno`。
[HTTP/3 监听入口](../libx/x/http/server.c)在端口为 0 且 UDP 地址冲突时，撤销本轮
TLS 监听，重新向内核申请一对端口，最多尝试 8 次。两个监听都成功后才发布 Alt-Svc。
指定端口发生冲突、证书配置错误或其他失败时，调用方直接收到错误，已有明文监听仍可用。

## 复查

在回环地址预占 160 个 UDP 临时端口，再用 5 个进程各执行 60 轮
[H3 并发冷启动](../libxpp/xpp/http/client_runtime_test.cpp)。修复前观察到两次冲突导致
启动失败。修复后观察到四次冲突，300 轮均成功。另在本地测试构建中，在 QUIC 绑定前
临时占用刚选出的 TCP 同号 UDP 端口。连续占用 1 次、3 次后均恢复，连续占用 8 次时
返回系统错误。

使用已启用 QUIC 和 HTTP/3 的构建运行[监听回归](../libx/x/http/server_h3_listen_test.cpp)，
核对自动端口、显式指定端口的冲突回滚、证书失败后的重试及关闭时的资源释放。

```sh
./build/libx/x/http/xhttp_test --gtest_filter='HttpServerH3ListenTest.*'
./build/libxpp/xpp/http_client_runtime_test --gtest_filter='H3/*SimultaneousCold*' --gtest_repeat=60
```
