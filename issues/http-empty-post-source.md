# 空 POST 意外读取标准输入

2026-12-20 已修复。普通 HTTP 和 SSE 的 POST 共用同一个请求体选择逻辑。

## 现象

本地转发应用把一个空请求体转发给回显服务。给客户端的标准输入写入 17 字节
测试字符串后，回显包含了这 17 字节。标准输入已到 EOF 时，请求仍使用了分块编码。

## 原因与修复

只设置 `CURLOPT_POST` 时，libcurl 仍需从某处读取上传数据。
`on_read` 为空时，默认读取源是标准输入。
[xHttpSetPost](../libx/x/http/client_private.h) 对这种请求显式传入空字符串作为
`CURLOPT_POSTFIELDS`。提供 `on_read` 时仍由回调报告字节数、暂停、失败或 EOF。

## 验证

[回归用例](../libx/x/http/client_test.cpp) 在 HTTP/1.1 服务端核对
`Content-Length: 0`、分块编码头及收到的字节数，覆盖普通 POST 和 SSE POST。
输入为空和含有测试字符串时分别运行一次。

```sh
cmake --build build --target xhttp_test
./build/libx/x/http/xhttp_test --gtest_filter='HttpClientTest.PostWithoutAReader*' </dev/null
printf '%s' 'xpp-example-input' |
  ./build/libx/x/http/xhttp_test --gtest_filter='HttpClientTest.PostWithoutAReader*'
```
