# macOS 上 WebTransport 压测偶发建连超时

2026-12-29 已修复。[Go 压测客户端](../libxpp/bench/webtransport/go/client.go)显式绑定
`udp4` 的 `127.0.0.1:0`，把套接字交给 `quic.DialEarly` 使用。拨号失败或会话结束时
由客户端关闭套接字。TLS 主机名和 HTTP 的 `:authority` 继续使用 `localhost`。

## 现象和原因

在 macOS 27.0.1 上，每轮用同一客户端依次建立 32 条连接。158 轮中出现 3 次
`timeout: no recent network activity`。失败时客户端记录了 9 个发出的长头包，
收到 0 个。服务端收到了 Initial，处理成功，向对应源端口发送回复也成功。
三次超时对应两个源端口，在这两个端口上用普通 UDP 都复现了收不到回复的问题。

`quic-go v0.42.0` 的 `DialAddrEarly` 在本机使用双栈通配地址。系统可能为它选择
已有 IPv4 通配套接字占用的端口。发往 IPv4 回环地址的回复会交给先绑定的套接字。
这发生在客户端选端口时。服务端还有一类独立的 [TCP 和 UDP 同号端口冲突](http3-ephemeral-port-conflict.md)。

## 复现与验证

1. 在同一进程里创建三个 UDP 套接字。第一个绑定 `0.0.0.0:0`，记下端口。
2. 第二个用 IPv6，关闭 `IPV6_V6ONLY`，绑定 `[::]` 和刚才的端口。
3. 第三个绑定 `127.0.0.1:0` 作为回显端。用第二个套接字向它的 IPv4 映射地址
   发送一条消息。回显端按源地址原样回复，检查前两个套接字的可读状态。

本机上第二步绑定成功，只有第一个套接字收到回显。显式绑定
`127.0.0.1` 的同号端口时，内核返回 `EADDRINUSE`，自动分配时会避开冲突。

按[压测说明](../libxpp/bench/webtransport/README.md)构建，服务端使用 4 个 worker。
每轮重启服务端，使用 `--measure URL CA bidi 32 64 1024 --sessions 32`。
修复后连续 160 轮共 5,120 条连接全部首次建连成功，回显内容和 FIN 校验通过。
