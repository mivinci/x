# 暂停上传时的提前响应与重定向重放

2026-12-24 两个原始回归已修复。[原生 HTTP 客户端](../todos/native-http-client.md)
现由请求层统一决定何时停止上传和允许重放。下方保留旧版 libcurl 的对照结果。

## 复现

在 macOS 系统 libcurl 8.7.1 上，先用一个还没产生数据的 channel 发起 POST。
服务端直接返回 405 并保留连接。客户端已经收到完整响应，却一直等到两秒的总超时。
另一条路径先上传 7 个字节，服务端读完后返回 307 和 Location。libcurl 回退失败后
仍向目标发出一次空 POST，调用方看到目标返回的 200。

用已配置的构建目录执行[上传回归](../libxpp/xpp/http/serve_test.cpp)，在修复前后
对照响应状态、生产者释放和目标路由的调用次数。

```sh
cmake --build build --target http_serve_test http_client_test xhttp_test
./build/libxpp/xpp/http_serve_test --gtest_filter='UploadTest.*'
./build/libxpp/xpp/http_client_test --gtest_filter='ClientSendTest.Redirect*'
./build/libx/x/http/xhttp_test --gtest_filter='HttpClientTest.KnownLength*:HttpClientTest.BorrowedBytes*'
```

## 修复

- [libx 客户端](../libx/x/http/client.c) 在最终拒绝响应头结束时停止读取上传源，
  解除遗留的发送暂停，保留接收背压。迟到的生产者恢复操作可安全完成，错误正文继续到达。
  1xx 和允许边上传边下载的 2xx 继续按双向流处理。
- [内存正文](../libx/x/http/client.h) 由调用方借给请求，重放时游标归零。
  [C++ 适配器](../libxpp/xpp/http/client.h) 将 Bytes 持有到完成回调。
  读回调即使给出了长度也是一次性来源，只有首次有效读取直接 EOF 才能确认是空正文。
- 跳转需要重放一次性来源时，在目标收到请求前终止传输，C 侧报告错误码 65，
  C++ channel 侧报告 Body 错误。旧版 libcurl 的 HTTP/2 头回调直接报错会连带终止其他流，
  当时由该请求的进度回调执行取消。原生引擎按流结束传输，其他流可继续收发。

## 旧版 libcurl 验证

| 构建或对端 | 结果 |
| --- | --- |
| 系统 libcurl 8.7.1 与 Homebrew 8.24.0 | 各跑 10 轮上传、跳转及对照用例，合计 520 次测试和 1,360 条逐项观察通过。系统库完整套件另有[已知 mTLS 失败](macos-system-curl-mtls.md) |
| Homebrew 严格 H3 | 10 轮。307 重放的 65,555 字节逐字节相同，308 拒绝已消费的 channel，目标新增请求数为 0，随后同一客户端的 H3 GET 成功 |
| 独立 H1 回环服务，系统与 Homebrew | 240/240 通过。覆盖跨端口跳转、103、正向代理、`no_proxy` 及跳转前后切换代理路由。80 次拒绝重放均未请求目标 |
| 12 个上游 libcurl 构建，明文 H1 和 h2c | 两个原始回归共 24/24 通过。144 条检查一次性来源的观察中，重定向目标收到 0 次请求 |

上游构建覆盖 8.5.0、8.7.1、8.8.0、8.9.0、8.9.1、8.10.0、8.10.1、8.11.0、
8.11.1、8.13.0、8.14.0 和 8.14.1。扩展验证中，8.10.0 的未知长度 H2 上传
可能在 EOF 挂起，8.10.1 对提前结束的空错误响应可能返回发送失败。
所测 8.10.1 至 8.14.1 在首字节前暂停并收到带正文的 H2 303 时也可能返回发送失败。
保留这些错误以免把截断或未完成的响应报告成成功。
