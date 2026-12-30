# poll 下多 worker HTTPS 请求超时

2026-12-30 已修复。复核[服务生命周期](../todos/service-lifecycle.md)时，
Linux ARM64 的 HTTP 客户端在多 worker 测试中等待响应超过 4 秒。
基线 `21af741e` 和工作区均可复现。

## 复现

```sh
cmake -S . -B build-poll-https -G Ninja -DCMAKE_CXX_STANDARD=20 -DX_TLS_BACKEND=openssl \
  -DHAS_SYS_EVENT_H=OFF -DHAS_SYS_EPOLL_H=OFF -DX_HAS_SPAWN_CLOSEFROM_NP=OFF
cmake --build build-poll-https --target http_serve_workers_test -j 3
./build-poll-https/libxpp/xpp/http_serve_workers_test \
  --gtest_filter=ServeWorkersTest.HttpsNegotiatesOnEachWorkerAndKeepsConnectionsOnTheirLoop \
  --gtest_repeat=20
```

## 原因与验证

一次记录中，HTTP/1.1 的三次请求都成功。HTTP/2 首次请求时，客户端读到
`EAGAIN`，仍需等待读事件。客户端发现目标掩码与之前相同，跳过了重新注册。
在事件回调返回前又有 255 字节到达。poll 模拟边沿触发时用 `FIONREAD` 检查
回调是否读空，把新到的数据误判为尚未处理的旧数据，于是暂停了后续读通知。

[客户端](../libx/x/http/client_transport.c)在 poll 和 WSAPoll 下处理读通知后，
如果仍需等待可读，就显式重新注册。Linux ARM64 的 OpenSSL 构建在 poll、epoll 上
分别重复通过 20 轮，macOS 的 mbedTLS 构建在 poll 上重复通过 20 轮。
每轮检查 HTTP/1.1 和 HTTP/2 各三次请求、连接归属、服务退出和端口重绑。
