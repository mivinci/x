# HTTP/3 关停测试假定控制流最先到达

2026-12-28 已修复。

## 现象与原因

Debian ARM64 上，`HttpServerH3Test.ShutdownSendsGoawayAndDrainsAdmittedRequest`
曾在接收首条单向流后断言失败。用例预期流 ID 为 3，实际先收到 11。
[服务端](../libx/x/http/proto_h3.c)依次创建控制流、QPACK 编码流和解码流。
这些流独立传输，接收顺序可能与创建顺序不同。

## 复现与验证

在开启 QUIC 和 HTTP/3 的构建里反复运行关停用例。旧用例遇到 QPACK 流先到就会失败。
[修正后的用例](../libx/x/http/server_h3_test.cpp)保留各单向流的前缀，解码流类型和帧边界，
在控制流上检查 GOAWAY 指示的首个拒绝请求 ID。之后仍要读完已接纳请求的响应，并核对
排空和关闭回调各执行一次。

```sh
cmake -S . -B build-h3 -G Ninja -DX_TLS_BACKEND=openssl -DX_QUIC=ON -DX_HTTP3=ON
cmake --build build-h3 --target xhttp_test -j 4
build-h3/libx/x/http/xhttp_test --gtest_filter=HttpServerH3Test.ShutdownSendsGoawayAndDrainsAdmittedRequest --gtest_repeat=100
```

Debian ARM64 共享库构建连续通过 100 轮。macOS 上用 OpenSSL C++11、OpenSSL C++20、
OpenSSL 共享库、mbedTLS 共享库、ASan 和 TSan 各通过 50 轮。
