# macOS 系统 libcurl 与客户端证书

2026-12-24 已随[原生 HTTP 客户端](../todos/native-http-client.md)迁移解决。HTTPS 通过
`xTlsClientCtxCreate` 加载客户端身份，OpenSSL 和 mbedTLS 都已覆盖有效证书、错误 CA、
缺少证书和加密私钥。下文保留 2026-12-23 在 macOS arm64 上的系统库对照记录。

## 现象

[双向 TLS 测试](../libx/x/http/https_test.cpp)要求客户端提供证书。
基线 `3a2cb79` 与多线程调度器工作区中的旧客户端通过 `CURLOPT_SSLCERT` 和 `CURLOPT_SSLKEY`
分别传入 PEM 证书和私钥路径。两份源码均使用 Release、C++20 和 `X_TLS_BACKEND=openssl`。

| 客户端链接的 libcurl | 基线 | 调度器工作区 |
| --- | --- | --- |
| 系统 8.7.1，SecureTransport | 3 次握手失败 | 3 次握手失败 |
| Homebrew 8.24.0，OpenSSL 4.1.1 | 3 次通过 | 3 次通过 |

失败时服务端报告 `TLS handshake failed`，客户端返回 curl 错误码 35，HTTP 状态码为 0。
工作区使用系统库运行完整的 `xhttp_test` 时有 244/245 通过，唯一失败项为
`HttpsMtlsTest.MtlsWithClientCert`。另跑的 C++ HTTP 客户端测试 24/24 通过。

## 复现

在 `3a2cb79` 的仓库根目录使用两个独立构建目录。系统库一组将 `Libcurl_INCLUDE_DIRS` 设为
macOS SDK 下的 `usr/include`，将 `Libcurl_LIBRARIES` 设为该 SDK 下的
`usr/lib/libcurl.tbd`。Homebrew 一组使用其 curl 安装目录下的 `include` 和
`lib/libcurl.dylib`。用 `otool -L` 核对每组 `libxhttp.dylib` 的实际依赖。
分别在两个构建目录执行以下命令。

```sh
cmake --build . --target xhttp_test
./libx/x/http/xhttp_test --gtest_filter=HttpsMtlsTest.MtlsWithClientCert --gtest_repeat=3
```

当前版本可用 `--gtest_filter='HttpsMtlsTest.*'` 复核全部客户端证书场景。
