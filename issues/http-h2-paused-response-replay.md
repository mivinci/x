# HTTP/2 并发下载在暂停时丢失响应数据

2026-12-20 已修复。回归用例见 [serve_test.cpp](../libxpp/xpp/http/serve_test.cpp)
的 `ServeTest.PausedHttp2DownloadPreservesEveryByteWhileAnotherStreamRuns`。

## 现象

在 Linux arm64 上通过同一条 h2c 连接并发下载文件时，libcurl 报告成功并收到
3,145,729 字节，C++ 调用方读到 EOF 时只得到 3,112,961 字节，少了 32,768 字节。
慢速读取使响应通道填满，另一个流仍在接收数据。

## 原因与修复

响应通道满时，C++ 适配器将当前块交给一个等待空位的 `send()`，向 libx 返回正值。
libx 保存该块并暂停接收。恢复时，适配器已经持有这块数据，只需确认这次重放。

多路复用时，`curl_easy_pause` 返回后，同一轮处理仍可能把后续 DATA 交给
`write_callback`。旧实现把新数据传给等待重放的适配器，适配器将新块当成
已经持有的块确认。传输层和应用层的字节数由此出现差异。

[客户端](../libx/x/http/client.c) 在暂停期间对后续写回调返回 `CURL_WRITEFUNC_PAUSE`，
让 libcurl 保存这些数据。`xHttpClientResume` 先交付 libx 保存的原块，
等应用确认后再恢复接收。应用可以再次暂停或拒收。

## 验证

用例预热一条 h2c 连接，同时请求两份各 5 MiB 加 1 字节的非均匀数据，
先读完一个响应，再读取另一个。每次至多读取 8 KiB，逐段比对内容并检查总长度。
Linux arm64 的 ASan 构建中，仅移除暂停期间的写回调判断，连续 5 次内容比对失败。
恢复判断后，连续 5 次完整通过。

在启用 HTTP/2 的构建中运行以下命令。

```sh
cmake --build build --target http_serve_test
./build/libxpp/xpp/http_serve_test \
  --gtest_filter=ServeTest.PausedHttp2DownloadPreservesEveryByteWhileAnotherStreamRuns \
  --gtest_repeat=5
```
