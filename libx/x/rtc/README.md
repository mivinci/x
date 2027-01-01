# WebRTC DataChannel 协议栈

这里实现 C99 的 **Sans-I/O** 协议栈。所有报文通过内存传递。
宿主提供单调时间，管理套接字、DNS、网卡枚举、事件循环和定时器。宿主可以是
[xpp 默认驱动](../../../libxpp/xpp/rtc/README.md#调用示例)、应用自己的 C 驱动或内存测试夹具。

- `xice` 负责 ICE 候选、STUN 事务、TURN 分配与拆帧、检查、提名、授权和原生数据报。
- `xrtc` 在 `xice` 上组合 SDP、DTLS、SCTP、DCEP 和 WebRTC DataChannel。
  每个连接持有[自研 C99 SCTP](../../../todos/rtc-transport.md#自研-sctp) 关联，按流核算发送额度。
  usrsctp 与 `rtc-sctp` 用作独立互通对端。
- 首版 [DTLS 适配层](../../../todos/rtc-transport.md#dtls-适配层)按 `X_TLS_BACKEND` 选择
  OpenSSL 或 mbedTLS。握手完成且对端证书匹配 SDP 指纹后，连接才能启动 SCTP。
  首版发布后再按[触发条件](../../../todos/rtc-transport.md#后续评估)评估自研 DTLS 协议层。
- 两个目标共用本目录的构建入口。公开符号使用 `xRtc` 前缀，内部头使用 `*_private.h`。

## 宿主驱动

宿主串行驱动一个 ICE 或 PeerConnection 实例，传入逻辑端点、地址、信令、收到的报文、
应用消息与单调时间。通过 `PollWrite` 取得报文并回报提交结果，通过 `PollEvent` 和
`PollRead` 分别领取事件和应用数据。`PollTimeout` 返回下一绝对期限，宿主到期时调用
`HandleTimeout`。所有权与重试规则见 [C 接口](../../../todos/rtc-transport.md#c-接口)。

默认配置构建 `xice` 和 `xrtc`，`X_TLS_BACKEND=none` 时提供原生 ICE。
用 `-DX_COMPONENTS=rtc -DX_TLS_BACKEND=openssl -DX_BUILD_TESTS=ON` 单独构建 C 协议测试。
`xice_test` 验证原生打洞和中继，`xrtc_protocol_test` 验证各子协议，`xrtc_test` 驱动
两个 PeerConnection 完成从 SDP 到 DataChannel 消息的全链路测试。
纯 C 宿主可在进程启动时调用 [`xCryptoProviderInit()`](../crypto/provider.h)，让密码后端提前加载
系统配置和证书时间转换所需的时区数据。xpp 驱动自动调用这一入口。握手和密钥生成仍使用
密码库的安全随机源。Linux 下可用 [系统调用检查](../../../scripts/check-rtc-io.sh)复核首次交换。
详见[宿主调用约定](../../../docs/libx/rtc.md#host-contract)与[验收记录](../../../todos/rtc-transport.md#实施进度)。
