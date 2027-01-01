# RTC 传输层设计与执行计划

2026-12-31 已在新目录 [libx/x/rtc/](../libx/x/rtc/README.md) 和
[libxpp/xpp/rtc/](../libxpp/xpp/rtc/README.md)独立实现原生 ICE 数据报和
浏览器兼容的 WebRTC DataChannel。默认构建已切换到 RTC，旧 P2P 模块已移除。
迁移说明见 [C 协议层](../docs/libx/rtc.md#migrating-c-applications)和
[C++ 驱动](../docs/libxpp/rtc.md#migrating-from-p2p)。

**整个 `libx/x/rtc/` 采用 Sans-I/O。** C99 协议栈接收输入、推进状态、产出报文、
事件和下一期限。`libxpp/xpp/rtc/` 提供默认驱动，负责网络 I/O 和事件循环。
纯 C 调用方可以接入自己的网络栈，也可以只用内存和手动推进的时钟驱动协议。

**首版自研 C99 SCTP，DTLS 复用 OpenSSL 或 mbedTLS。** STUN、TURN、ICE、SDP、DCEP 和
DataChannel 也由 libx 实现。两个 DTLS 后端共用一套私有接口，密码运算始终交给成熟密码库。
首版发布后再按[触发条件](#后续评估)评估自研 DTLS 协议层。

**第一项验收**是用两个 C ICE 实例在内存中直连，全程使用手动时钟，套接字和事件循环的
创建次数均为零。给双方注入本地端点，交换凭据和 host 候选，只转发对端报文，模拟 STUN 服务器静默。
双方应在收集期限前选定直连路径、双向交付完整数据报，关闭后释放全部协议资源。
再用 xpp 驱动和真实 UDP 重跑同一场景。见[执行顺序](#执行顺序)和[回归基线](#回归基线)。

## 模块边界

| 层次 | 目标与入口 | 职责 |
| --- | --- | --- |
| C 协议 | `xice`、`x::ice`，`<x/rtc/ice.h>` | ICE 凭据和候选、STUN 事务、TURN 分配、检查与提名、数据报、授权和重启。 |
| C 协议 | `xrtc`、`x::rtc`，`<x/rtc/peer_connection.h>` | 组合 `xice`、SDP、DTLS、SCTP、DCEP 和 DataChannel，向驱动提供一个会话入口。 |
| C++ 驱动 | `xpp::ice`，`<xpp/rtc/ice_transport.h>` | 枚举网卡、解析域名、管理 UDP 和 TURN 所需的 TCP/TLS 连接、收发、时钟与唤醒，提供 `IceTransport`。 |
| C++ 绑定 | `xpp::rtc`，`<xpp/rtc.h>` | 复用同一驱动，提供 `PeerConnection`、`DataChannel`、等待、流、背压与取消。信令通道由应用选择。 |

两个组件的 C 符号统一用 `xRtc` 前缀，宏用 `XRTC_`，C++ 类型统一放在 `xpp::rtc`。
例如只链接 `xpp::ice` 的程序直接包含成员头，使用 `xpp::rtc::IceTransport`。
原生实现、成员头和模块测试放在两个 `rtc/` 目录，C++ 聚合头放在
`libxpp/xpp/rtc.h`。旧调用方需迁移源码并重新链接。显式选择组件时，C 应用按需选择
`ice` 或 `rtc`，C++ 应用同时选入 `net`。

两种入口共享 ICE 数据路径。协议层用地址族、地址字节、IPv6 作用域、端口和逻辑端点 ID
描述路径。驱动独占套接字、网络回调和系统定时器，负责对接线程与事件循环。
C 公开头、内部实现和协议后端都遵守这条边界。

```text
libxpp/xpp/rtc/   IceTransport     PeerConnection / DataChannel
                       └──────────┬──────────┘
                                Driver ↔ xSocket / DNS / xEventLoop / xTimer
                           ↓ Handle*  ↑ Poll*
────────────────────────────── C API ───────────────────────────────────────
libx/x/rtc/      native datagrams     SDP / DCEP / SCTP / DTLS
                        └────── ICE / STUN / TURN ─────┘
```

| `libx/x/rtc/` 下的目录或文件 | 归属与分工 |
| --- | --- |
| `stun/`、`turn/`、`ice/` | `xice` 负责报文编解码、事务、候选收集、选路和路径维护。 |
| `peer_connection.c`、`peer_signaling.c`、`sdp.c` | `xrtc` 负责顶层事件、协商和身份绑定。 |
| `peer_transport.c`、`peer_inbox.c` | 驱动传输协议，按逻辑通道保存跨关联的未读消息和接收额度。 |
| `dtls/` | `xrtc` 的 [DTLS 适配层](#dtls-适配层)对接两套完整的 DTLS 实现。 |
| `sctp/` | `xrtc` 的[自研 SCTP](#自研-sctp)负责关联、流、可靠性、流量控制和拥塞控制。 |
| `datachannel/` | `xrtc` 负责 DCEP、逻辑通道、流编号和消息类型映射。 |

[组件清单](../cmake/XComponents.cmake)先注册 `ice`，再让 `rtc` 依赖 `ice`。
[原生构建](../libx/CMakeLists.txt)只加载一次 `libx/x/rtc/CMakeLists.txt`。
两个目标显式列出各自源码和公开头，[安装规则](../cmake/XInstall.cmake)按所选组件
安装到 `include/x/rtc/` 和 `include/xpp/rtc/`。跨库调用走 `xice` 的公开接口，
库内共享的声明放在 `*_private.h`。绑定和测试在
[libxpp 的 CMake 文件](../libxpp/xpp/CMakeLists.txt)按组件筛选。

默认构建提供原生 ICE，启用 TLS 时同时提供 WebRTC。`xice` 复用
[xcrypto](../libx/x/crypto/CMakeLists.txt) 的哈希与 HMAC，`X_TLS_BACKEND=none` 可用内置实现。
`xcrypto` 当前公开链接 `xbase`，RTC 对 `xbase` 的使用限于错误、内存和数据结构等基础设施。
原生协议目标独立于 `xnet`。`xrtc` 直接编入 C99 SCTP，
usrsctp 和 `rtc-sctp` 仅供互通测试。按 `X_TLS_BACKEND` 为每个构建选择一个 DTLS 后端。
显式指定 `openssl` 或 `mbedtls` 时检查对应能力，`auto` 沿用项目的探测顺序。
显式选择 `rtc` 时，若指定 `none` 或缺少可用后端，配置阶段报告所缺能力并停止。
同时选入 `net` 时构建 xpp 驱动，例如 `-DX_COMPONENTS='rtc;net'`。
在绑定目标上声明 `xpp::net` 和运行时依赖，源码构建与[安装包](../cmake/xConfig.cmake.in)
按同一条件导出对应目标和头文件。

## 谁持有状态

| 对象 | 所有权和生命周期 |
| --- | --- |
| xpp 驱动或 C 宿主 | 独占一个顶层协议实例及其外部资源，维护端点 ID 到真实或模拟传输的映射，管理在途操作和唤醒。 |
| `xRtcPeerConnection` | 持有 ICE 实例、协商状态、DTLS、SCTP 和通道。宿主只驱动顶层实例，所有子协议共用一个最近期限。 |
| `xRtcDtls` | 每个 DTLS 关联独占一个后端上下文，持有证书与密钥引用、收发队列、握手总期限和后端的下一期限。 |
| `SctpAssociation` | 持有单个关联的序号、重传队列、拥塞窗口、接收窗口及按需分配的流。各流分别核算待发、在途和重组数据。 |
| `xRtcIceTransport` | 持有逻辑端点、当前路径和正在协商的代次。独立使用时由宿主直接驱动。重启期间保留同一传输句柄。 |
| `IceGeneration` | 一次协商的凭据、角色、tie-breaker、本地与远端候选、收集进度、检查表和有效路径集合。 |
| `IceEndpoint` | 记录端点 ID、传输类型和实际绑定地址。TURN 分配另有逻辑 ID，引用承载它的端点。最后一代解除引用后通知驱动释放。 |
| `IceCandidate` | 描述地址、类型、优先级、foundation 和 base。本地 host、srflx、prflx 可以引用同一个端点。 |
| `IceCheck` | 一次有明确发起方、目标、事务和期限的连通性检查，成功后按实际映射构造有效候选对。 |
| `IcePath` | 记录代次、端点、远端地址、直连或中继类型、可用载荷上限及授权状态。选定路径独立于检查表的排序和裁剪。 |

候选和检查按需分配。按 RFC 8445 §6.1.2.5 为整组检查表设置可配置的候选对上限，默认 100。
队列和期限表保存稳定 ID，排序只移动 ID。
代次内按组件、传输方式、本地 base 端点和远端地址裁剪重复检查。不同 TURN 分配有
独立的端点身份。公开查询返回调用方持有的快照，便于比较重启前后的路径和计数。

## C 接口

`xRtcIceTransport` 和 `xRtcPeerConnection` 使用不透明句柄，数据通道由 `xRtcChannelId` 标识。
同一实例的调用由宿主串行化。每次调用同步返回，所有通知由宿主主动取出。
创建时复制配置，输入缓冲只借用到调用返回，需要保留的字段由协议层持有。
原生 ICE 直接交换结构化参数、候选和结束标记，WebRTC 入口处理 SDP。
创建通道时通过输出参数交付逻辑句柄，SCTP 流编号稍后分配。通道状态归连接所有，
句柄用稳定的 `ChannelId` 引用它。连接销毁前，宿主负责结束对这些句柄的访问。

下表以 `xRtcPeer` 为函数前缀，独立 ICE 入口用 `xRtcIce` 加同名后缀。
输入带同一时间域内单调不减的 `uint64_t now_ns`。轮询返回 `xErrno_Ok` 表示取得一项，
`xErrno_Again` 表示当前无此类输出。空数据报和零时刻均为有效值。

| 拟议调用 | 数据流 |
| --- | --- |
| `xRtcPeerHandleRead` | 传入端点 ID、本地和远端地址，以及一份完整 UDP 数据报或一段有序的 TURN 流字节。 |
| `xRtcPeerHandleWrite` | 提交一条应用消息。容量不足时返回 `xErrno_Again`，调用方保留原消息。 |
| `xRtcPeerHandleEvent` | 提交本地端点和服务器地址，报告枚举与解析完成、传输就绪、可写、关闭或失败。 |
| `xRtcPeerPollWrite` / `xRtcPeerHandleWriteResult` | 取得一份待发报文的借用视图、端点、目的地址及操作 ID，回报本次提交结果。 |
| `xRtcPeerPollEvent` | 取出收集请求、端点释放、信令、状态变化、通道通知或错误。 |
| `xRtcPeerPollRead` | 取出带通道标识的完整应用消息。独立 ICE 入口交付原生数据报。 |
| `xRtcPeerPollTimeout` / `xRtcPeerHandleTimeout` | 查询下一绝对期限，到期时用实际的 `now_ns` 推进所有已到期的协议工作。 |

### 收发与时间

1. **提交。** `PollWrite(now_ns)` 核对操作的代次和期限，应用数据另验选定路径和授权。
   取到报文后，在同一实例上立即用 `HandleWriteResult` 回报提交结果。视图有效至回报时。
   驱动提交异步写前先取得自有缓冲。成功表示驱动已接纳整份报文，协议层出队一次，
   STUN 检查从此时开始计时。底层稍后失败时用 `HandleEvent` 按操作 ID 报错。
   TCP/TLS 的部分写由驱动保留偏移，按序续写剩余字节。
2. **受阻。** 仅当驱动未接纳任何字节时可回报 `xErrno_Again`。原报文留在协议层，该端点暂停出队。
   其他端点和期限继续推进。可写通知到达后重新核对代次、授权及有效期再尝试。
   永久错误结束对应操作。应用消息获本地接纳、驱动接纳报文和对端确认是三个不同的时点。
3. **交付。** `PollEvent` 与 `PollRead` 成功时把结果所有权转给调用方，结果可独立于会话存活，
   用对应的释放函数归还一次。控制输出和应用数据分别使用有界队列，独立计算额度。
   慢消费者触发背压时，驱动仍处理握手、提名、授权和 TURN 续期。
4. **唤醒。** 每次输入、协商提交或发送回报都可能产生新输出或改变最近期限。
   驱动处理就绪输出后重新查询 `PollTimeout`，无期限时撤销唤醒。预算耗尽仍有就绪工作时
   主动续调度。提前或过期的唤醒按当前期限表复核，重复通知只处理一次。
5. **关闭。** `Close` 幂等地产出协议收尾报文和释放事件。宿主可驱动到终态或在截止时中止。
   `Destroy` 同步释放实例内的状态与剩余队列。宿主先隔离迟到的完成事件，再销毁实例，
   即使提前中止也要回收所有外部资源。

### xpp 驱动

`libxpp/xpp/rtc/driver.h` 中的 `xpp::rtc::_::Driver` 在所属循环上驱动一个顶层实例。
收到收集请求后并行枚举 IPv4、IPv6 接口和解析服务器地址。每绑定一个端点或解析出
一个地址就提交一次结果，最后标明该代外部输入已齐。
驱动在挂接协议实例时调用 [`xCryptoProviderInit()`](../libx/x/crypto/provider.h)。
对循环内文件访问有约束的宿主可在进程启动时提前调用，检查返回值后再创建连接。
驱动提供安全随机输入。WebRTC 模式下，驱动在生成本地 SDP 前通过 C 接口准备内存中的
证书和密钥。密码库对象封装在 C 层，SDP 指纹和后端握手共用同一份本地证书。
纯 C 宿主也可以直接提供预先绑定的端点和解析完成的地址。

驱动复用 [xSocket](../libx/x/base/socket.h)、[绑定与地址查询](../libx/x/base/net_io.h)、
[异步 DNS](../libx/x/net/dns.h) 和[安全随机源](../libx/x/base/random.h)。
用所属循环的时钟提供 `now_ns`，按[定时器契约](../libx/x/base/event.h)用
`xTimerStartManagedAt` 安排一次最近唤醒。先登记操作和所有权，再调用可能同步完成的后端。
回调只暂存结果，等当前协议调用和发送回报结束再处理。状态提交后再唤醒应用。
拒绝、取消、超时与迟到响应共用一次完成判定。最后一个持有者退出时解除所有注册。

## WebRTC 数据传输

### DTLS 适配层

首版以 DTLS 1.2 为互通基线。`dtls/dtls.c` 负责会话生命周期、指纹核对、报文队列和握手总期限。
`dtls/openssl.c` 与 `dtls/mbedtls.c` 实现 `dtls/backend_private.h` 中的同一组操作。
所选密码库负责完整握手、记录层、加解密、防重放和握手重传。关联保留本地身份引用，
直到后端上下文销毁。后端回调只访问当前实例的内存。

`dtls/dtls_private.h` 定义以下库内接口。宿主始终通过 [PeerConnection 的 C 接口](#c-接口)驱动。

| 操作 | 契约 |
| --- | --- |
| `xRtcDtlsCreate`、`xRtcDtlsStart` | 创建独占上下文。按 SDP 协商的角色和当前 ICE 路径载荷上限启动握手。 |
| `xRtcDtlsHandleEvent` | 接收本轮已提交的远端指纹集合和选定路径载荷上限的变化。由上层按关联 ID 过滤迟到事件。 |
| `xRtcDtlsHandleRead`、`xRtcDtlsPollWrite` | 输入 ICE 解封后的一份 DTLS 数据报，输出发往 ICE 的完整数据报，保留每个数据报的边界。 |
| `xRtcDtlsHandleWrite`、`xRtcDtlsPollRead` | 接纳一份完整 SCTP 报文，或取出一份已认证的 SCTP 报文。按当前路径扣除 DTLS 开销后向 SCTP 报告可用载荷上限。 |
| `xRtcDtlsPollTimeout`、`xRtcDtlsHandleTimeout` | 返回最近绝对期限。到期后推进后端并重新收集输出，握手总期限到达时终止该次握手。 |
| `xRtcDtlsPollEvent` | 交付身份验证成功、对端关闭或失败事件，携带阶段与原因。 |
| `xRtcDtlsClose`、`xRtcDtlsDestroy` | 有序关闭时先输出关闭通知。销毁时释放上下文、身份引用和剩余队列，创建失败时由创建方回收部分构造的资源。 |

- **身份。** `PeerConnection` 传入本轮 SDP 的远端指纹集合。若 ClientHello 早于 Answer 到达，
  可推进握手，待指纹可用后再核对对端证书。只有握手完成且指纹匹配才向 SCTP 开放收发。
  最终描述缺失所需指纹、缺少对端证书或指纹不匹配时终止关联，清理未验证数据。
  [RFC 8842 §5](https://www.rfc-editor.org/rfc/rfc8842.html#section-5)
- **收发。** 接纳 SCTP 报文后，适配层持有明文直至后端写入完成，后端暂时受阻时继续同一次写入。
  DTLS 与 ICE 之间用有界队列转移整份数据报的所有权。驱动回报 `Again` 时由
  ICE 保留已生成的密文，按[发送契约](#收发与时间)重试。
  DTLS 的握手重传由后端产生，应用数据的丢包恢复由 SCTP 负责。
  [RFC 8261 §3](https://www.rfc-editor.org/rfc/rfc8261.txt)
- **计时。** 会话把后端重传期限和握手总期限的最小值交给顶层，与 ICE、TURN、SCTP
  的期限合并。每次推进后重新查询。没有新包时也能重传。总期限与重传同时到达时总期限优先。
  提前、重复或旧关联的唤醒按当前关联和期限复核。本端完成握手后仍把对端重发的握手报文
  交给后端处理，以恢复丢失的最后一组握手报文。

| 后端 | 数据报与重传 | 时间验收 |
| --- | --- | --- |
| OpenSSL | 按构建能力选用 `BIO_s_dgram_mem` 或保留数据报边界的自定义内存 BIO。通过 `SSL_get_event_timeout` 和 `SSL_handle_events` 推进，旧版适配 `DTLSv1_get_timeout` 和 `DTLSv1_handle_timeout`。 | 将剩余时间换算为宿主时钟的绝对期限，区分立即处理和无期限。4.1.1 内部读取真实时钟，用真实时间验收重传。 |
| mbedTLS | 通过 `mbedtls_ssl_set_bio` 接入内存队列。`mbedtls_ssl_set_timer_cb` 的回调用本次输入的 `now_ns` 计算中间与最终期限。 | 最终期限触发握手推进，重新设置覆盖旧期限，取消时清空。用手动时钟逐一验证到期前、到期时、重复唤醒和退避。 |

后端依据见 [OpenSSL 数据报 BIO](https://docs.openssl.org/4.0/man3/BIO_s_mem/)、
[期限查询](https://docs.openssl.org/4.0/man3/SSL_get_event_timeout/)、
[事件处理](https://docs.openssl.org/4.0/man3/SSL_handle_events/)、
[4.1.1 时钟](https://github.com/openssl/openssl/blob/openssl-4.1.1/ssl/d1_lib.c#L569-L585)
和 [mbedTLS 定时器](https://mbed-tls.readthedocs.io/en/latest/kb/how-to/dtls-tutorial/)。

**独立试验。** 在 macOS arm64 上，mbedTLS 4.3.0 客户端与 OpenSSL 4.1.1 服务端通过内存
交换 DTLS 1.2 数据报。正常交付和丢弃首个 ClientHello 两组都完成服务端证书校验与 8 字节回显。
丢包组将客户端时钟推进到 1000 ms 后触发重传。RTC 集成阶段另验双方 SDP 指纹与通道消息。

### 自研 SCTP

在 `libx/x/rtc/sctp/` 实现面向 WebRTC DataChannel 的 C99 协议栈，作为
`xrtc` 的私有实现。每条协商好的 DTLS 连接上最多维护一个 SCTP 关联，多条通道共享它。
SCTP 向下与 DTLS 交换完整的 SCTP 报文，向上与 DataChannel 交换带流编号和 PPID 的消息。
各关联独立接收时间、随机输入和路径载荷预算。`xice` 独立负责打洞、选路和原生数据报。
每个关联管理内存上限和每条流的发送额度，所有流共用关联的拥塞窗口。
[RFC 8261 §6](https://www.rfc-editor.org/rfc/rfc8261.txt)
· [RFC 8841 §7](https://www.rfc-editor.org/rfc/rfc8841.html#section-7)

| 私有文件 | 职责 |
| --- | --- |
| `sctp_private.h`、`association.c`、`handshake.c` | 关联生命周期、收发与期限入口、握手和关闭。 |
| `packet.c`、`chunk.c` | 校验和、报文与块的编解码、长度检查。 |
| `stream.c`、`reassembly.c`、`reconfig.c` | 流调度、序号、分片重组、重置和编号复用。 |
| `retransmit.c`、`congestion.c`、`reliability.c` | 确认、重传、窗口、部分可靠性和额度释放。 |

webrtc-rs 0.21.5 用 Rust 实现 `rtc-sctp`。`Endpoint` 分派入站报文，`Association` 处理
握手、重传、拥塞窗口和期限，`Stream` 处理消息和可靠性。外层驱动注入时间并取走输出。
这里由 `PeerConnection` 直接持有关联，按需创建流。DCEP 与空消息的 PPID 映射归 DataChannel。
[协议结构](https://github.com/webrtc-rs/rtc/blob/v0.21.5/rtc-sctp/src/lib.rs)
· [关联轮询](https://github.com/webrtc-rs/rtc/blob/v0.21.5/rtc-sctp/src/association/mod.rs#L588-L723)
· [流事件](https://github.com/webrtc-rs/rtc/blob/v0.21.5/rtc-sctp/src/association/stream.rs#L61-L88)

1. **关联与可靠传输。** webrtc-rs 普通握手按 DTLS 角色选择发起端。libx 按 RFC 8841 §9.3
   在 DTLS 指纹验证通过后由双方主动发送 INIT，覆盖交叉 INIT、握手重传、正常关闭和中止。
   DCEP 开流时用 DTLS 角色分配奇偶编号。实现 CRC32C、分片重组、
   DATA/SACK、序号回绕、快速重传、超时退避、接收窗口和拥塞控制。现有
   [xCrc32](../libx/x/crypto/crc32.h) 使用另一种多项式。
   [上游启动逻辑](https://github.com/webrtc-rs/rtc/blob/v0.21.5/src/peer_connection/transport/sctp/mod.rs#L318-L327)
   · [RFC 8841 §9.3](https://www.rfc-editor.org/rfc/rfc8841.html#section-9.3)
   · [RFC 9260](https://www.rfc-editor.org/rfc/rfc9260.html)
2. **通道语义。** 支持多流、有序和无序、可靠传输、限次及限时重传。按消息记录可靠性，
   区分零次重传和可靠模式。放弃已发送的消息后，按连续可跳过的序号用 FORWARD-TSN 推进接收端。
   确认或放弃时按流释放额度，每个字节只结算一次。DCEP 控制消息始终可靠有序。
   流双向重置完成后才允许复用编号。丢掉上次重置的响应后立即重开并关闭同编号通道，
   两端仍须分别收到两次关闭，旧响应只能结算原请求。
   [RFC 8831 §6](https://www.rfc-editor.org/rfc/rfc8831.html#section-6)
   · [RFC 8832 §6](https://www.rfc-editor.org/rfc/rfc8832.html#section-6)
   · [丢失重置响应](https://github.com/webrtc-rs/rtc/blob/v0.21.5/tests/data_channel_reuse_while_reset_result_lost_rtc2rtc.rs)
3. **路径与背压。** 支持独立于 ICMP 的路径 MTU 探测，切路后重新探测并重置拥塞状态。
   限制重组字节、分片数和排队消息数。为协商允许的单条消息预留重组空间，验证分片占满
   接收窗口时仍能补齐消息。应用恢复读取后，即使没有新包到达也要继续交付已就绪消息。
   驱动回报 `Again` 时保留同一次提交。等待可写的时间计入消息寿命，只有已接纳的重传才消耗重试额度。
   尚未协商消息交错时，Drop 沿用 [16 KiB 分块](../libxpp/examples/drop_transfer.h)，
   另按对端 SDP 和本地预算校验每条消息。用大文件与并发小消息验证跨流调度。
   [RFC 8831 §5](https://www.rfc-editor.org/rfc/rfc8831.html#section-5)
   · [RFC 8831 §6.6](https://www.rfc-editor.org/rfc/rfc8831.html#section-6.6)
   · [接收窗口恢复](https://github.com/webrtc-rs/rtc/blob/v0.21.5/tests/sctp_receive_buffer_deadlock.rs)
   · [慢读恢复](https://github.com/webrtc-rs/rtc/blob/v0.21.5/tests/data_channel_backpressure_rtc2rtc.rs)

**隔离依据。** macOS arm64 上十个独立进程调用 usrsctp 0.9.5.0 的
`usrsctp_init_nothreads(0, NULL, NULL)`，每次都新增一个 `SCTP iterator` 线程。
该版本启用 IPv4 或 IPv6 时还会枚举网卡，`usrsctp_handle_timers` 推进全局时钟。
互通夹具在独立进程管理参考库的初始化、计时与退出。
[初始化](https://github.com/sctplab/usrsctp/blob/0.9.5.0/usrsctplib/netinet/sctp_pcb.c#L6424-L6435)
· [迭代线程](https://github.com/sctplab/usrsctp/blob/0.9.5.0/usrsctplib/netinet/sctp_bsd_addr.c#L169-L195)
· [接口枚举](https://github.com/sctplab/usrsctp/blob/0.9.5.0/usrsctplib/netinet/sctp_bsd_addr.c#L395-L405)
· [计时队列](https://github.com/sctplab/usrsctp/blob/0.9.5.0/usrsctplib/netinet/sctp_callout.c#L145-L171)

**互通基线。** 2026-12-31 在 macOS arm64 上将 `rtc-sctp` 0.21.5 与 usrsctp 0.9.5.0
直接通过内存报文队列连接。usrsctp 主动发起，Rust 端分别主动和被动建立。每种角色运行
五种场景。正常回显作为对照，另四种都丢弃 Rust 发出的首个 DATA 包，分别验证可靠重传、
零次重传、50 ms 消息过期及零次重传时再丢首个 FORWARD-TSN。十项通过。
可靠模式完整交付 16 KiB，部分可靠模式跳过受损消息。每项都交付同流后续的 12 字节消息，
Rust 端每次累计释放 16,396 字节，最终缓冲归零。试验范围为两个参考库的 SCTP 层。
自研 SCTP 要分别与这两个对端复现上述语义，再用真实 DTLS、DCEP 和浏览器验证完整链路。

## 候选收集与选路

`ice/session.c` 管理每代协议状态，`ice/transport.c` 让普通数据报直接走选定路径，
避免为每个数据报分配控制事件或遍历检查表。

- **并行收集。** `ice/session.c` 和 `ice/relay.c` 根据驱动提供的端点和服务器地址生成 host 候选及 STUN、TURN 请求。
  每个有效映射立即去重发布，分别记录已完成请求和成功映射。收集超时只取消未完成的收集操作。
  本地收集结束每代报告一次。获得远端凭据和可配对候选即可检查。提名完成或发出本代
  结束标记后停止发布候选。收到远端结束标记后忽略同代后续的信令候选。
- **统一调度。** `ice/checklist.c` 对初始和增量候选使用同一套配对、排序和节奏控制。
  触发检查优先，普通检查按优先级推进。候选对预算、在途事务和发送预算分开记账。
  按检查表上限为每个获准检查的候选对预留一个事务位置，发出时才分配报文缓冲。
  为提名、触发检查、中继维护和授权检查保留独立额度，防止静默地址占满所有槽位。
  发送被接纳后才进入 `InProgress`。暂时受阻的检查保留在队列中，容量释放或可写时唤醒。
  永久错误结束对应检查并释放额度。
- **验证与提名。** `stun/message.c` 和 `ice/checklist.c` 按请求用途校验响应类型、事务 ID、收发路径和所需的完整性。
  检查表分别维护待检查、已验证、已选定三种结果。按角色和 tie-breaker
  处理冲突，角色变化后重算优先级。控制方对选中的有效候选对发送 `USE-CANDIDATE`，
  被控方在收到提名且相应路径验证成功后确认。已验证的 prflx 与其他直连路径共同参与选择。
  等待更优路径有独立上限，受应用总期限约束。正常响应、增量候选和超时调用同一决策函数。
- **回收备用端点。** 提名完成后保留 3 秒供迟到的检查使用。到期释放未选中的本地端点，
  对空闲中继发送零寿命 Refresh，保留选中路径的响应队列和授权计时。
  [RFC 8445 §8.3.1](https://www.rfc-editor.org/rfc/rfc8445.html#section-8.3.1)
- **失败判定。** 暂时没有同地址族候选时继续等待后续信令或入站检查。结合收集进度、
  远端结束标记、剩余检查和 ICE PAC 等待期限判定失败。远端遗漏结束标记时用 PAC 兜底。
  单个等待超时只结束该次等待，整轮协商另有取消和截止条件。参照 RFC 8445、8838 和 8863。

`All` 默认优先直连，同时准备已配置的中继。`DirectOnly` 只使用本端直连候选，
`RelayOnly` 只发布和使用本端中继候选。C 层管理 TURN 认证、分配、权限、通道绑定、
续期和帧边界。驱动提供 UDP 数据报或到 TURN 服务器的 TCP/TLS 字节流，负责连接、
TLS 服务器身份验证与读写。C 层对流输入增量拆帧，服务器到对端使用 UDP。
参照 RFC 8656 和 RFC 8835 §3.4。
NAT 诊断比较同一端点在不同 STUN 服务器观察到的完整映射地址和端口。过滤行为仍未知。
默认检查只使用收集、信令交换或经过验证的对端通信所得到的候选。

- **可选端口策略。** 端口预测与生日碰撞均默认关闭，双方独立配置。C 用
  `xRtcIcePortStrategy.predicted` 设置每代最多 10 个预测端口，通过
  `xRtcIceSetBirthdayLimit` 或 `xRtcPeerSetBirthdayLimit` 设置每代最多 512 个生日检查。
  C++ 通过 `xpp::rtc::IceOptions::ports` 的 `predicted` 和 `birthday` 设置这两项。
  `RelayOnly` 拒绝非零配置。重启沿用设置，每代独立收集、去重和计数。
- **映射观测。** `ice/ports.c` 按同一 IPv4 端点首次成功提交 STUN 请求的顺序检查各个映射。
  同一 IP 上至少两个不同目标的映射端口以固定非零步长变化时才预测，步长绝对值上限为 20。
  丢失或重复的观测使预测失效。仅有一次观测时只发布实际映射。
  映射 IP 改变时停止为该端点生成提示。所有端点共享本代限额。
- **信令和检查。** 原生 ICE 通过带关联映射的候选事件交换预测。完整 SDP 把预测端口附在真实
  `srflx` 候选上，Trickle 在结束标记前为该候选发送一次带扩展的更新。双方收集结束后，
  同代映射对应的预测才能占用检查表空位。普通检查优先，随后在已有套接字上试预测端口，
  最后按需启动生日碰撞。每个预测最多成功提交一次，沿用 ICE 节奏和总期限。
  首条路径验证成功后停止额外尝试，选路仍需通过认证与提名。
  [C 接口与信令约定](../docs/libx/rtc.md#optional-ice-port-checks)
- **生日碰撞。** 每端选取一个有两个不同 STUN IPv4 地址观测的本地端点，在同代
  `srflx` 上交换稳定或变化的映射结果及预算。映射变化侧提出前 32 个端口，映射稳定侧保留
  原套接字，分批补齐剩余的目标端口。两侧均从 1024–65535 均匀采样，直接丢弃小于 1024 的
  16 位样本，并跳过已观测端口和重复目标。两端角色互补且均结束
  收集后取较小预算。`max_pairs` 默认为零，允许 100 个常规检查对加上协商额度，
  显式正值限制检查表总量。双方按本地进度分批增加检查，每批最多 4 个。变化侧发过预测时，
  按每个预测 50 ms 加 500 ms 响应时间估计对端的尝试窗口。稳定侧复用早先预测打开的回程路径。
  变化侧逐批通过 `BindBirthday` 请求宿主在同一接口上绑定 UDP 套接字。部分成功的端点
  可立即使用，未补齐当前批次或仍有受阻的生日检查时暂停申请。新端点只检查稳定地址。
  首条路径验证成功后撤销剩余绑定请求，沿用 ICE 提名和授权流程。
  `xpp-birthday` 随完整 SDP 或 Trickle 更新透传，大于 32 时由 `xpp-birthday-limit`
  携带总额。原生 ICE 通过 `Birthday` 信令传递，保留原信令大小和端口数组布局。
  [宿主绑定和回收约定](../docs/libx/rtc.md#birthday-checks)

## 连接和应用契约

- **网络恢复。** `ice/checklist.c` 分别处理 NAT 保活与对端发送授权。按 RFC 7675 独立计时，
  默认每次从 4 至 6 秒间随机选取检查间隔，距最后一次有效确认达到 30 秒就停发该路径的应用数据。
  重启时保留当前代和待选代，按 ICE 凭据区分两轮的信令。旧路径仍获授权时继续传输。
  新路径提名完成后在一次协议调用中切换，回收旧代。旧代结果只能结算所属操作。新一轮失败时
  检查原路径是否仍有效。两条路径都不可写时施加背压，驱动收到恢复或最终失败事件后唤醒等待者。
- **数据报。** 原生接口按完整数据报提交，支持空报文，保留 STUN 控制报文格式。
  只在 WebRTC 模式启用 DTLS 分流。直接路径和 TURN 解封后的数据使用同一套路径匹配和
  长度检查。超过上限显式报错。发送成功表示本地接纳，`xErrno_Again` 表示可以等待可写后重试。
- **WebRTC。** `peer_connection.c` 管理 SDP、DTLS 角色和 SCTP 参数。
  收到 [DTLS 适配层](#dtls-适配层)的身份验证成功事件后启动 SCTP。ICE 重启时结合双方的
  `tls-id`、指纹、角色、SCTP 端口及关联状态判断能否复用。复用时更新路径载荷预算，
  通知 SCTP 重新探测 MTU 并重置拥塞状态。需要重建时隔离旧关联的报文和期限，
  向旧通道交付明确的关闭原因。参照 RFC 8842、RFC 8831、RFC 8832。
- **状态和错误。** 收集进度、ICE 检查、路径可写性、DTLS、SCTP 和通道分别维护状态。
  ICE 的 `Connected` 代表已有有效路径，`Completed` 代表提名完成。
  `PeerConnection` 在选路、DTLS 和 SCTP 都就绪后报告连接成功。短暂的 `Disconnected`
  允许恢复。终态错误记录阶段、代次、协议原因和底层 `xErrno`。
- **跟踪。** `stats()` 提供选定路径、候选与检查数量、阶段时间、重传和失败原因。
  在 `X_TRACING` 下，驱动把协议事件交给[原生追踪](../libx/x/base/trace.h)，关联收集、检查、
  提名、授权过期、重启、TURN 续期和握手。事件只携带阶段、时间、会话、代次和路径等元数据。

### xpp 接口草案

2026-12-31 修订。面向原生端点的 `IceTransport` 和面向 WebRTC 的 `PeerConnection`
共享 ICE 配置、路径快照和错误类型。应用负责收发信令，xpp 驱动在所属循环持续推进协议。
本地配置和状态提交用 `Result<T>`，等待一个结果用 `Promise<Result<T>>`，连续交付用
`Stream`。表中的 `Result<T>` 指 `xpp::rtc::Result<T>`。
见[发起和应答示例](../libxpp/xpp/rtc/README.md#调用示例)。

| 调用 | 返回值 | 完成条件 |
| --- | --- | --- |
| `PeerConnection::builder().build()` | `Result<PeerConnection>` | 校验配置、绑定当前循环、创建本地句柄。 |
| `create_data_channel(label, options)` | `Result<DataChannel>` | 同步登记通道和接收队列，交付 `Connecting` 句柄。 |
| `set_local_description()` | `Result<void>` | 按信令状态生成并提交本地描述，启动相应代次的收集。 |
| `local_signals()` / `apply_remote_signal(signal)` | `Stream<Result<Signal>>` / `Result<void>` | 按序取走本地信令，或将一条远端信令交给协商状态机。 |
| `connected()` / `channel.opened()` | 各为 `Promise<Result<void>>` | 前者等待传输可用，后者等待指定通道打开。允许多个等待者。 |
| `incoming_channels()` / `channel.messages()` | `Stream<Result<DataChannel>>` / `Stream<Result<Message>>` | 分别交付对端打开的通道、该通道收到的整条消息。 |
| `channel.send(message)` / `channel.try_send(message)` | `Promise<Result<void>>` / `Result<void>` | 前者等待打开和容量，后者立即尝试。成功均表示本地接纳整条消息。 |
| `channel.writable(bytes)` | `Promise<Result<void>>` | 等待通道打开且当前额度足够，实际提交时重新核对。 |
| `state()` / `states()` / `stats()` | `PeerState` / `Stream<PeerState>` / `PeerStats` | 读取当前快照、订阅最新状态、按需取得统计快照。 |
| `restart_ice()` / `rollback()` | 各为 `Result<void>` | 登记重新协商意图，或撤销尚未完成的本地 Offer。 |
| `close()` / `closed()` | `void` / `Promise<Result<void>>` | 连接和通道都能幂等发起关闭，等待者另行观察最终结果。 |

#### 配置和所有权

- `PeerConnection::builder()` 和 `IceTransport::builder()` 接受同一份 `IceOptions`。
  其中 `Vec<IceServer>` 保留服务器顺序，每项拥有 URL 列表和可选 TURN 凭据。
  传输策略用 `IcePolicy` 表达。连接与通道队列的字节和条数上限放在 `Limits`，默认有界。
  用 `.ice(options).limits(limits).build()` 一次校验配置。缺少 TURN 配置的 `RelayOnly`、
  不完整的凭据和构建时缺失的传输能力都会在此处返回错误。
  `PeerConnection` 默认使用 `SignalingMode::Trickle`。只能交换整份 SDP 的应用在构建时
  指定 `.signaling(SignalingMode::Complete)`。
- 首版在所属循环提交协商和数据，跨循环提交返回 `WrongLoop`。用 `spawn_local` 或
  `Executor` 固定会话任务。复制连接或通道只共享句柄，内部只有一个原生资源所有者。
  通道、流和待定操作保留所需状态。显式关闭对所有副本生效，最后一个持有者释放时也在
  所属循环清理。`closed()` 只观察关闭结果，避免等待本身阻碍释放。
- `Promise` 首次轮询时开始等待或提交，丢弃等待只移除该等待者。循环退出使用
  `.into_result()` 观察运行时取消。协议错误由 `Error` 携带 `kind`、阶段、代次和原因。
  公共接口支持 C++11 和 `-fno-exceptions`，协程示例受 `XPP_HAS_COROUTINES` 保护。
  成员头直接包含依赖，`<xpp/rtc.h>` 只导出成员头。
- 单独使用 `IceTransport` 时，`gather(role)` 启动首轮收集，`connected()` 等待选定路径可写。
  两端用 `local_signals()` 取得 `Stream<Result<IceSignal>>`，用
  `apply_remote_signal(const IceSignal &)` 交换原生参数、候选和结束标记，按凭据区分代次。
  `IceSignal` 只携带原生 ICE 信息。WebRTC 的 `Signal` 另含 SDP 描述和媒体段标识。
  `try_send_datagram(Bytes)`、`datagrams()`、`max_datagram_size()` 沿用
  [WebTransport 数据报接口](../docs/libxpp/webtransport.md#streams-and-datagrams)。
  `datagrams()` 交付 `Stream<Result<Bytes>>`，空报文是一个有效项。

#### 协商与信令

初始发起方先创建通道，再调用 `set_local_description()`。首个通道声明设置
`negotiation_needed`，使初始 Offer 包含数据通道所需的 SCTP 描述。
具体通道的 label、协议和可靠性由后续 DCEP OPEN 传递。
建立关联后追加带内通道直接复用它。应用可在处理远端 Offer 后决定何时应答。
`apply_remote_signal(const Signal &)` 在返回前复制需要保留的字段，调用方能在冲突处理后重试。

| 信令状态 | 输入 | 结果 |
| --- | --- | --- |
| `Stable` | `set_local_description()` | 提交 Offer，进入 `HaveLocalOffer`。 |
| `Stable` | 应用远端 Offer | 保存待定远端描述，进入 `HaveRemoteOffer`。 |
| `HaveRemoteOffer` | `set_local_description()` | 提交 Answer，完成本轮描述交换，回到 `Stable`。 |
| `HaveLocalOffer` | 应用匹配的 Answer | 提交本轮描述，回到 `Stable`。 |
| `HaveLocalOffer` | 收到冲突的 Offer | 返回 `OfferCollision`。让步方可先 `rollback()` 再应用该 Offer，另一方丢弃冲突轮次的信令。 |

同一连接的修改按所属循环上的提交顺序串行执行。首次发起数据协商前至少声明一条通道。
状态不允许的本地提交返回 `InvalidState`，校验失败保留上一份可用描述。

需要预览时，`create_offer()`、`create_answer()` 返回 `Result<SessionDescription>` 草稿。
`set_local_description(draft)` 校验来源和版本后走同一提交路径。创建草稿只准备描述，
提交时才改变信令状态并发布。应用只转发 `local_signals()` 的输出。

- `Signal` 是带类型的自有值，`kind()` 区分 `Offer`、`Answer`、`Candidate` 和 `EndOfCandidates`。
  `SessionDescription` 用 `String` 持有 SDP。候选保留 `candidate`、`sdpMid`、`sdpMLineIndex`、`usernameFragment`
  的浏览器对应字段。空候选串表示对应代次的结束标记。信令适配器负责序列化，
  区分协商轮次和 ICE 代次，凭据相同的多轮协商也能匹配到各自的应答。
- 默认 Trickle 模式先发布已提交描述，再交付其中尚未包含的候选，最后发出本代结束标记。
  按代次有界暂存早到的候选，拒绝过期或归属不明的候选。完整 SDP 模式在收集结束后
  只发布一份包含候选和结束标记的描述。两种模式的信令流都持续到连接关闭。
  本地提交前预留描述的位置，回滚清除已撤销轮次的待发信令。
- `restart_ice()` 登记意图。信令回到 `Stable` 且前一轮 ICE 选路完成或回退后，
  `negotiation_needed` 才提醒应用提交新的本地描述。提交前的重复请求合并。
  选路期间新建的带内通道复用当前协商。信令阶段的 `NotFound` 映射为 `StaleSignal`，
  保留 `Stage::Signaling`、原始错误和代次。
  回滚保留尚未满足的请求，完成相应凭据替换的协商后清除它。重复预览同一次重启复用待定凭据。
  旧路径仍可用时 `connected()` 可立即完成。调用方通过选定路径的代次确认切换。
- `state()` 包含信令、收集、ICE、连接状态，另有 `negotiation_needed`、单调版本和
  `Option<SelectedPath>`。`states()` 每次订阅先交付当前快照，再按
  [watch 语义](../docs/libxpp/channels/watch.md)合并中间更新。选路改变也更新版本。
  终态快照保留失败原因，随后结束。逐次状态变更可从跟踪记录核对。单台 STUN 失败等
  可恢复诊断计入 `stats()`，其他服务器与已验证路径继续推进。

#### 通道与背压

- `create_data_channel(Str, const ChannelOptions & = {})` 当场复制 label 和选项，支持字符串字面量。
  首版使用带内 DCEP。创建时分配本连接内稳定的 `ChannelId`，`stream_id()` 返回
  `Option<StreamId>`。确定 DTLS 角色后分配线上编号，流重置完成后可复用编号。
  `id()`、`stream_id()`、`label()`、`state()` 从本地快照读取。逻辑 ID 区分同名通道、
  复用编号和迟到回调。迁移旧 `p2p::DataChannel::id()` 的线上编号比较时改用 `stream_id()`。
- `ChannelOptions` 默认有序可靠。用 `Reliability::reliable()`、
  `Reliability::max_retransmits(n)`、`Reliability::max_lifetime_ms(ms)` 表达互斥模式。
  显式零次重传表示仅初次发送。消息交付顺序由 `ordered` 独立控制。
- 本地创建的通道收到 DCEP ACK 后完成 `opened()`。已打开时立即完成，关闭时唤醒等待者并返回错误。
  取消一次等待后可继续等待原通道。对端发起的通道先注册消息队列、提交 ACK，
  再交付给 `incoming_channels()`，即使应用晚取句柄也能收到首条消息。
- `Message::text(String)` 和 `Message::binary(Bytes)` 区分空文本与空二进制。`send(Message)`
  持有待发送的消息。`try_send(const Message &)` 在通道打开前或容量不足时返回 `Again`，
  调用方保留消息供重试。超过单条或硬预算上限返回 `TooLarge`。检查连接和通道额度与提交
  是同一次操作。`writable(bytes)` 与 `try_send` 共用就绪条件，包含排队次序和消息大小。
  可写通知只反映当前状态，竞争者可能先占用额度。
  同一通道按首次轮询顺序接纳等待中的发送，`try_send` 遇到前序等待者返回 `Again`。
  等待队列也有条数和字节上限，超出时拒绝新等待并返回 `QueueFull`。取消等待撤销排队，
  接纳后只提交一次。关闭时唤醒所有等待写入的操作。应用层送达确认由业务协议处理。
- 信令、入站通道和每条通道的消息各有独立的单消费者队列。同源第二条活跃流首次拉取时返回 `Busy`。
  同一条流遵循 [Stream 契约](async-stream.md)，取消待定的 `next_result()` 保留队首。
  `DataChannel::close()` 停止新发送并排空尾消息。失败时先交付已接纳项，再交付一次错误和 EOF。
  `PeerConnection::close()` 关闭整个关联，需排空通道的应用先等待通道完成。
  接收队列满时尽可能通过 SCTP 接收窗口向发送方传递背压。超出硬上限时向受影响的通道
  报告 `QueueFull` 并关闭该通道。控制报文和定时器继续推进。信令队列溢出时显式报告协商失败。
- xpp 分开记录等待接纳的消息和 SCTP 已接纳的有效载荷。自研 SCTP 按流报告确认或放弃
  所释放的字节数，按流编号及其所属通道核销连接和通道额度。重传共用原始额度。
  用重复确认、部分确认后放弃、重置及编号复用验证每个字节只释放一次，
  通过后再公开 `outstanding_bytes()`。

#### Drop 迁移约束

[现有信令代码](../libxpp/examples/drop_signal.h)把候选发送结束与通道打开一起等待。
新接口中 `EndOfCandidates` 只表示本代候选收集结束。`local_signals().for_each(...)`
将跨重启运行，传输任务只等待 `channel.opened()`。在同一作用域并行驱动发送、接收和业务，
用 [`race` 的完成与取消语义](../docs/libxpp/promise/combinators.md)处理信令中断或传输结束。
保留业务完成确认。浏览器按消息类型处理重复协商，转发候选标识和本代结束标记。

当调用方需要带外协商时，再加入按指定 `StreamId` 建立通道的选项，
单独验证 ID 冲突、两端就绪条件与关闭后复用。

#### 参考实现

2026-12-31 核对 webrtc-rs 的两个仓库。按版本号取正式版 `0.21.5` 和预发布版
`0.22.0-alpha.2`，另核对 `webrtc@dcc5179` 对应的 `rtc@1f8c48b`。
这些是 API 设计参考，构建依赖见[模块边界](#模块边界)。

- `rtc` 用 `handle_read`、`poll_write`、`poll_event` 和 `poll_timeout` 等方法推进协议，
  `webrtc` 的异步驱动对接运行时。本设计沿用这条边界，并让宿主显式回报发送接纳结果。
  [协议入口](https://github.com/webrtc-rs/rtc/blob/1f8c48b7ac1e8e3aa48c669df7b130172ff92076/src/peer_connection/handler/mod.rs)
  · [异步驱动](https://github.com/webrtc-rs/webrtc/blob/dcc517902bc756e67727e44f6eda57169178cf5c/src/peer_connection/driver.rs)
- 异步层将构建、应用句柄和驱动分开。数据通道可以先创建，再等待打开。webrtc-rs 的
  Trickle 示例由应用缓存抢先到达的本地候选，xpp 将这个顺序约束收进 `local_signals()`。
  [PeerConnection](https://github.com/webrtc-rs/webrtc/blob/dcc517902bc756e67727e44f6eda57169178cf5c/src/peer_connection/mod.rs)
  · [Offer 端示例](https://github.com/webrtc-rs/webrtc/blob/v0.22.0-alpha.2/examples/data-channels-offer-answer/data-channels-offer.rs)
  · [Trickle 示例](https://github.com/webrtc-rs/webrtc/blob/dcc517902bc756e67727e44f6eda57169178cf5c/examples/trickle_ice_common/mod.rs)
- 无参 `set_local_description()` 采用浏览器按当前状态生成描述的做法，冲突时由应用决定哪方让步。
  [W3C WebRTC 协商示例](https://www.w3.org/TR/webrtc/#perfect-negotiation-example)
- 采用 `rtc` 的逻辑通道 ID 和可选 SCTP 编号。webrtc-rs 异步层通过 `poll()` 交付通道事件，
  xpp 用 `opened()`、`messages()` 和 `closed()` 让多个等待者与唯一消息消费者同时工作。
  [通道标识](https://github.com/webrtc-rs/rtc/blob/v0.22.0-alpha.2/src/data_channel/mod.rs)
  · [发送接口](https://github.com/webrtc-rs/webrtc/blob/v0.21.5/src/data_channel/mod.rs)
  · [驱动与背压](https://github.com/webrtc-rs/webrtc/blob/v0.22.0-alpha.2/src/peer_connection/driver.rs)
- 主分支的协议核心增加了选中候选对变更事件，重启测试覆盖了回滚和并发协商。
  [路径事件](https://github.com/webrtc-rs/rtc/blob/1f8c48b7ac1e8e3aa48c669df7b130172ff92076/src/peer_connection/event/mod.rs)
  · [重启回归](https://github.com/webrtc-rs/rtc/blob/1f8c48b7ac1e8e3aa48c669df7b130172ff92076/tests/restart_ice_negotiation_needed.rs)

## 回归基线

2026-12-31 在 `b87fa5f6` 上用 macOS arm64、OpenSSL 和 mbedTLS 做了本机验证。
旧栈每套后端各通过 250 个相关用例，含本地 Pion TURN。下表记录额外实验的触发条件。
数值只描述这组本机故障复现。新实现的验收以数据交付、所选路径和协议事件为准。

| 场景 | 旧实现的观测与原因 | RTC 验收 |
| --- | --- | --- |
| 端口变化 | 两个原生 PeerConnection，单向延迟 80 ms，应答方对等通信端口与 SDP 不同。约 0.29 秒已有成功响应，控制方等待普通候选到 10 秒。两后端各 3 次均超时，去掉旧候选后 6 次都收到回声。 | 保留旧候选和省略旧候选都通过，交换角色再测。验证 prflx 在检查总超时前完成提名，双方路径对应且 DataChannel 回声一致。 |
| 事务占满 | 两端仅走 TURN，应答方已有对应 IP 的权限，等发起方先检查真实中继。中继前放 31 个静默地址时 6 次均成功，32 个时 6 次均失败。提交被拒后检查仍占用进行中状态。 | 固定上述用例，并围绕实际容量测试。观察有效候选收到请求，最终双向交付，所有事务退出。 |
| 部分收集超时 | 本机一台 STUN 成功、一台静默，两种顺序都丢掉成功映射。发布依赖全部请求结束。 | 有效 srflx 立即出现一次，结束标记一次。双端 STUN 静默时 host 直连先于收集期限完成。 |
| NAT 诊断 | 两台 STUN 返回不同 IP、相同端口，旧探测器只比较端口，分类为 Cone。 | 比较完整映射地址。过滤行为缺少观测时返回未知，诊断结果独立于选路。 |
| 提名与 Trickle | 被控方仅收到普通成功响应就开始发送。另一个用例中，IPv4 端先收到只含 IPv6 的描述，C++ 层提前关闭。 | 仅检查成功时保留有效路径，待提名完成再选定。结束标记前补入 IPv4 能建连。覆盖同角色冲突和迟到候选。 |
| 握手丢包 | 仅丢第一个 DTLS 报文，两后端各 3 次均只发送一次并超时。 | 在后端重传期限唤醒，真实双后端各自完成指纹校验和通道回声。 |
| 授权过期 | 初次连接后停止回应 31.5 秒，发出两次保活后仍能发送应用数据。 | 在 30 秒边界前后检查收发计数，过期后停发。旧响应无法恢复已过期路径。 |
| 数据报边界 | 原生报文以 `0x16`、`0x80` 开头时被分流，2300 字节只交付了 2048 字节。 | 核对首字节、空报文、边界长度和逐字节内容。超限返回明确错误，接收方只见完整报文。 |

回归用例见 [ICE](../libx/x/rtc/ice_test.cpp)、[TURN](../libx/x/rtc/turn/turn_test.cpp)、
[DTLS](../libx/x/rtc/dtls/dtls_test.cpp) 和 [C++ 连接状态](../libxpp/xpp/rtc/peer_connection_test.cpp)。

## 实施进度

2026-12-31 默认构建已接入 WebRTC DataChannel。C99 协议入口为
[`xRtcPeerConnection`](../libx/x/rtc/peer_connection.h)，C++11 应用从
[`xpp::rtc::PeerConnection`](../libxpp/xpp/rtc/peer_connection.h) 创建连接。
可直接构建 `xpp_rtc_echo` 与 `xpp_drop`。精简构建用 `-DX_COMPONENTS='rtc;net'` 选入 C++ 驱动。

| 验收场景 | 结果 |
| --- | --- |
| 浏览器 DataChannel | Chrome for Testing 与 Firefox 分别对接 OpenSSL、mbedTLS，原生端分别发 Offer、Answer，各测一次普通协商和一次 ICE 重启。16 种组合各连续通过 5 轮，共 80 次会话。覆盖空文本和空二进制、16 KiB 与 256 KiB 分片回显、64 条连续消息、第二条通道慢读后按序收齐 192 条消息、零重传无序通道与流重开。 |
| ICE 打洞 | 模拟单向 80 ms 延迟和端口变化，两端交换角色，并分别保留、移除失效地址。4 种组合都在 10 秒内完成提名与双向回显。 |
| 转发与授权 | 本地 Pion TURN 的 IPv4、IPv6 分别通过 UDP、TCP、TLS，双端只走中继，校验 16 KiB 数据和分配释放。31、32、64、99 个静默地址排在真实地址前时，后者仍能获得检查和提名。模拟断链验证了 30 秒授权失效和资源回收。 |
| SCTP | 与 usrsctp、rtc-sctp 分别重跑主动和被动的 5 组场景，另测 rtc-sctp 向本端发送的反向用例。共 30 组。确认、超时放弃和 FORWARD-TSN 丢失后的额度都正确结算。 |
| DTLS | 两个独立进程交换客户端和服务端角色，1200 和 576 字节两档 MTU 共 32 组通过。覆盖基线、首包和最后一组握手包丢失、乱序，以及客户端和服务端各自的延迟指纹与错误指纹。 |
| 重启和关闭 | 选路前到达的 ClientHello、双方同时发 Offer、回滚、重启失败回退、旧代授权过期、新路径接管、对端 TLS 身份变化后重建、同一流编号复用均已通过。跟踪测试用 Flight Recorder 验证同一会话跨代事件。 |
| 浏览器 ICE 重启 | 已安装 SDK 和 [独立示例](../libxpp/examples/rtc_echo.cpp) 的 `--restart` 模式均验证通过。Chrome、Firefox 和两套后端分别由浏览器或原生端发起重启，8 种组合均切到第 2 代。双方 ufrag 更新，原 SCTP 关联和浏览器 DataChannel 实例继续双向回显。[浏览器回归](../scripts/test-xpp-rtc.cjs) |
| 应用互通 | 新栈下的 Drop 对两套后端分别完成直连及双端中继，65 秒空闲期间保持同一连接。每组双向核验 262157 字节、四次断线、续传和取消。结束后两组中继分配计数都归零。 |
| 默认构建 | 移除旧 P2P 后，macOS 默认配置通过 212 项 CTest。mbedTLS 静态库、C++11、关闭 Fiber 通过 188 项，无 TLS 通过 186 项。OpenSSL 共享库、C++20、开启异常、Tracing 和 Simulation 通过 224 项。显式导出检查覆盖 `xice` 20 个和 `xrtc` 27 个符号。 |
| Linux ARM64 | 从离线镜像中排除 usrsctp 后，三种默认组件配置均能打包。自动探测 OpenSSL 和指定 mbedTLS 各通过 7 项相关测试，无 TLS 通过 4 项。两套 DTLS 后端均编译运行了 C++11 手册示例。 |
| SDK 和示例 | macOS 的默认、mbedTLS 静态和无 TLS 三份 SDK 搬迁后，C99 和关闭异常的 C++11 调用方均能链接运行。`xpp_rtc_echo` 改用 `Runtime::block_on` 后，两套后端与两种浏览器的全部 16 种组合再次通过。Drop 直连与双端中继共 4 组通过，退出后两组 TURN 分配均归零。 |
| 运行时回归 | ASan 与 UBSan 联合构建、TSan 独立构建各通过 7 项相关测试，均跑通 Chromium 的 4 种回显场景和 Drop 双向传输。启用 QUIC、HTTP/3 和 WebTransport 后，两个示例构建成功，9 项相关测试通过。 |

**关闭和回收。** 已把以下复现条件加入回归。

- 按逻辑 ID 读消息使用逐通道队列，通配读取遵循剩余消息的到达顺序。应用队列满时，
  等待接纳和等待 DCEP ACK 的消息继续占用 SCTP 窗口，空消息按一个线上字节计费。
  先完成额度移交再生成 SACK。连续替换关联仍保留旧 ID 和未读额度。
  [收件队列](../libx/x/rtc/peer_inbox.c) · [窗口回归](../libx/x/rtc/sctp/sctp_test.cpp)
- 同一批输入中通道打开、关闭并复用流号时，入站和关闭事件各自携带通道信息。
  `ChannelUpdate` 合并状态和可读通知，关闭事件接替未领取的更新。驱动用完一轮预算时，
  发送等待者保留位置，等到对应通道的终态事件再返回。关闭写受阻后，宿主可以回报
  `Writable` 或 `EndpointClosed`，每个端点只交还一次。
- 浏览器在同一批数据报中先完成通道重置，再中止 SCTP 关联。驱动先交付已确定的通道结果，
  其余通道收到原始失败阶段与原因。[C++ 生命周期回归](../libxpp/xpp/rtc/peer_connection_test.cpp)
- 两个通道共用已满的接收队列时关闭连接。宿主按到达顺序释放容量，取完 SCTP 已确认的
  消息后再观察各通道的结束状态。[C 协议回归](../libx/x/rtc/peer_connection_test.cpp)
- TURN 已接受 Allocate，成功响应仍在途中时关闭信令。原实现提前释放端点，服务器保留分配。
  现在关闭、回滚或收集超时都会排出一次零寿命 Refresh。对本地 Pion 服务暂扣响应，
  两套后端各 5 次都收到释放确认，剩余分配为零。TCP 和 TLS 写完后保留读端等待对端收尾。
  [协议回归](../libx/x/rtc/turn/turn_test.cpp) · [网络回归](../libxpp/xpp/rtc/ice_transport_test.cpp)
- 双方同时收集 host 和 TURN 候选，实际选中 host 直连。原实现持续刷新两条空闲分配。
  现在保留 3 秒后回收，实测两套后端分别经 UDP 和 TCP 接入本地 Pion 服务，4 组均从两条分配
  降至零，原通道随后继续传输。内存测试还检查了到期前 1 纳秒和恰好到期的行为。

**宿主初始化。** [Linux 系统调用检查](../scripts/check-rtc-io.sh)在独立进程中
跟踪协议实例的创建、两端握手、消息交换和销毁。两种启动方式下都没有观察到 socket、
网络收发、事件循环、系统定时器或后台线程创建。xpp 自动执行宿主初始化，纯 C 可在启动时
显式调用 `xCryptoProviderInit()`。初始化后，OpenSSL 和 mbedTLS 两套后端的首次协议交换
文件访问次数都为零。密码库仍向系统申请安全随机数。

纯 C 跳过宿主初始化时，OpenSSL 首次使用会加载系统配置，两种 DTLS 后端都可能触发时区文件读取。
检查脚本将这些冷启动文件访问单列记录，文件隔离的验收范围从宿主初始化完成开始。
无 TLS 的独立 ICE 在冷启动时也通过了零文件访问检查。

## 执行顺序

每项通过自身验收后勾选。阶段 1 至 3 交付可独立使用的 `xice` 和 xpp 驱动。
内存夹具就绪后，阶段 4、5 的 SCTP 开发可与阶段 6 的 DTLS 适配并行。
阶段 7 组合两层协议。阶段 8 至 10 完成 xpp、恢复测试、浏览器互通和 Drop 迁移。

- [x] **1. 建立协议边界。** 在新目录接入 `ice` 的 C99 目标、公开头和 Google Test。
  用 `-DX_COMPONENTS=ice -DX_TLS_BACKEND=none -DX_BUILD_TESTS=ON` 验证最小构建。
  仓库外的 C99 工程只链接 `x::ice`，创建、轮询和销毁实例。检查依赖与导出符号。
  建立双端内存夹具，支持手动推进时间、传入测试随机数据、按报文注入丢失和乱序。
  断言空闲时只有下一期限或外部输入能使实例继续推进。
- [x] **2. 跑通原生直连。** 实现逻辑端点、STUN 编解码与事务、增量收集、检查表、
  角色冲突和常规提名。先用 C 夹具完成首项验收，覆盖多 STUN、端口变化、Trickle、
  写阻塞后重试、重复超时和空数据报。再选入 `net`，接入 xpp 驱动和 `IceTransport`。
  用实际绑定地址、双方选定路径和往返内容断言成功。取消一次接收后下一次仍读到首包。
- [x] **3. 补齐中继与授权。** 在 `turn/turn_client.c` 和 `ice/checklist.c` 实现 TURN 分配、刷新、
  权限、通道、流式拆帧、授权和三种传输策略。内存测试覆盖分片、粘包、事务饱和、
  刷新失败和等待可写期间授权过期。xpp 驱动连接本地 TURN 服务验证 UDP、TCP、
  TLS、IPv6、部分写和资源回收。
- [x] **4. 实现 SCTP 关联与可靠传输。** 按[自研 SCTP](#自研-sctp)实现报文、握手、
  流与重传队列。先在两端内存夹具完成交叉 INIT 和 16 KiB 消息双向逐字节回显。
  丢掉首个 DATA 包，检查重传、去重和顺序。覆盖握手超时、序号回绕、快速重传、
  拥塞窗口收缩、零窗口恢复和关闭。单独推进一个关联的时钟，核对另一个关联的期限和计数。
- [x] **5. 补齐 SCTP 通道能力并验证互通。** 加入多流、无序、PR-SCTP、FORWARD-TSN、
  流重置及路径 MTU 探测。分别对接 usrsctp 和 `rtc-sctp`，在双方主动发起及参考端等待的
  场景重跑五组消息用例，核对交付内容、逐流计数和剩余额度。补测重置响应丢失、
  在途分片跨越期限和两条流同时受压。确认关联销毁后全部队列释放。
- [x] **6. 实现 DTLS 适配层。** 先定义[私有接口](#dtls-适配层)与共同测试，再分别接入
  OpenSSL、mbedTLS。同后端用两个内存实例互通。跨后端用两个独立构建的测试进程，
  由宿主转发报文，交换客户端和服务端角色各测一次。
  注入首包和最后一组握手报文丢失、乱序、写阻塞及重复唤醒。验证无新包时仍能重传，
  握手总期限能终止静默会话，提前关闭后释放上下文。按后端能力分别验证真实时间和虚拟时间。
- [x] **7. 组合 C PeerConnection。** 在 `xrtc` 中接入 SDP、DTLS、自研 SCTP、DCEP 和
  DataChannel。两个 C 实例在内存中完成协商与通道回显。覆盖先到的 ClientHello、
  正确和错误的双方指纹，验证本端认证成功前发出的 SCTP 包数为零，指纹错误时打开的通道数为零。
  重跑端口变化与握手丢包基线。覆盖协商前登记通道、奇偶编号、同名并发通道、
  关闭后编号复用、首条及尾条消息、空消息和对端消息上限。
- [x] **8. 交付 C++ 会话与信令流。** 在 `peer_connection.h`、`signal.h`、
  `data_channel.h`、`message.h` 和内部状态头中落实[xpp 接口草案](#xpp-接口草案)。
  验证先创建通道再发 Offer、同步收集仍先交付描述、完整 SDP 与增量两种交换、早到和重复候选。
  取消一个 `opened()` 等待后另一个能完成。慢读、容量释放和取消同时发生时逐条核对消息。
  覆盖 `try_send` 失败后重试原消息、回调内关闭、最后一个句柄释放和循环退出时的等待者清理。
- [x] **9. 验证重启与诊断。** 让两个代次短暂并行。分别模拟旧路可用、旧路授权过期、
  新路成功、新路失败和迟到的旧代事件。验证同时发 Offer、回滚、重复请求与协商中再次重启。
  复用关联时核对路径 MTU 与拥塞状态更新，重建时检查旧期限和旧报文无法改变新关联。
  核对同一信令流跨代可读、路径变化时状态订阅能感知、消息顺序、重启前后的统计快照和
  [Flight Recorder](../docs/libxpp/tracing.md#flight-recorder) 事件。确认最后一个关闭动作释放所有端点和计时器。
- [x] **10. 迁移与发布。** 独立 RTC 示例分别用两套 DTLS 后端与 Chrome、Firefox
  验证双向消息、零次重传、慢读恢复和通道重开。通过后再迁移
  [Drop](../libxpp/examples/drop.cpp) 的[信令](../libxpp/examples/drop_signal.h)、
  [浏览器端](../libxpp/examples/drop_page.h)和[消息传输](../libxpp/examples/drop_transfer.h)。
  验证首代收集结束后信令流保持打开，文件传输能开始，信令中断能中止等待。
  用[浏览器回归](../scripts/test-xpp-drop.cjs)验证直连和双端中继、65 秒空闲、四次重连、
  双向字节校验、续传及取消。同步补齐手册、SDK 和迁移说明。

  - [x] 两套后端、两个浏览器和两种 SDP 角色完成独立示例验收，Drop 直连与中继通过回归。
  - [x] 完成 C99 和 C++11 手册、可搬迁 SDK、旧调用方迁移说明及宿主初始化后的 I/O 检查。
  - [x] 切换默认构建，移除旧组件、Drop 旧信令分支和 usrsctp 构建依赖，验证 TLS 与无 TLS 配置。

## 验证与发布

- **C 协议测试。** 只用两端实例、内存队列、测试用随机输入和手动时钟。把一端的
  `PollWrite` 结果复制进队列，回报接纳，再把报文交给另一端的 `HandleRead`。
  无就绪工作时跳到下一次报文交付或两端最早期限。注入静默、地址变化、丢包和乱序，
  核对双方路径、消息、重传次数与终态。关闭后检查无残留写入、期限和未释放的结果。
  对真实时钟后端单独运行内存互通测试。
- **隔离检查。** 检查 C 的公开头、对象文件引用和运行中的后端。从协议实例创建到销毁，
  验证网络 I/O、网卡枚举、DNS、事件循环、系统定时器和后台线程创建次数均为零。
  宿主初始化完成后的首次及后续协议交换还需通过零文件访问检查。
  Linux 装好 `strace` 后用 `sh scripts/check-rtc-io.sh build-rtc` 复测。脚本分开记录
  冷启动和宿主已初始化两种结果，单列密码库的熵源调用。
  只选 C 组件时单独检查链接接口，防止通过绑定依赖引入网络库。
- **驱动测试。** 结合[模拟网络](../libx/x/sim/network.h)和
  [UDP 测试](../libxpp/xpp/test/simulation/udp_test.cpp)验证外部资源生命周期。
  注入同步完成、提交拒绝、过期唤醒、取消和旧代回调，检查每项操作只结算一次，
  空闲时等待下一次输入或期限。固定输入与种子，保存失败的[决策日志](trace-to-simulation.md)。
  真实回环与 TURN 联测复用相同的双端业务断言。
- **构建与所有权。** macOS 和 Linux 分目录验证 `X_TLS_BACKEND=openssl`、`mbedtls`，
  核对 `auto` 实际选中的源文件和链接库。`none` 下分别验证独立 ICE 构建成功和
  显式请求 `rtc` 时的配置错误。覆盖 C++11、C++20、异常和 fiber 开关、
  `X_SIMULATION` 与 `X_TRACING` 的开关组合。分别运行 ASan 和 TSan。
  用 `compile_commands.json` 核对实际标准，每个公开头作为首个包含文件编译。
- **组件隔离。** 测试只选 `ice`、只选 `rtc`、两者分别选入 `net` 及默认构建。显式选择已移除的 `p2p` 时检查配置错误。
  在缺少 usrsctp 和 Rust 工具链的环境构建并消费 `x::rtc` 与 `xpp::rtc`，
  核对源文件、包含链、导出符号和传递依赖。参考 SCTP 实现作为独立对端运行。
  按[组件打包验收](component-packaging.md)验证静态库、共享库、
  [导出白名单](../scripts/export-allowlist.txt)和搬迁后的仓库外消费工程。
- **实际网络。** 当需要发布直连率或调整默认选路策略时，采集跨运营商、移动网络、
  CGNAT、IPv6 和 UDP 受限网络的样本。按网络组合记录尝试总数、直连、中继、失败阶段及建连耗时。
  用相同工作负载对照每连接内存、热路径分配和 CPU。

## 后续评估

- **原生 DTLS 协议层。** 首版发布后，若完整握手需要可重复的虚拟时钟重放，
  且现有后端在目标平台上无法满足，先保留最小复现，再评估维护原生协议层的成本。
  以同一套 `xRtcDtls` 私有接口接入候选实现。RTC 维护握手状态机、分片重组、记录层、
  防重放和重传。按实际需要扩展 [xcrypto](../libx/x/crypto/CMakeLists.txt) 的密码后端接口，
  由成熟密码库提供安全随机数、密钥交换、签名验签、密钥派生和认证加密。
  参考 webrtc-rs 的 [rtc-dtls](https://github.com/webrtc-rs/rtc/blob/v0.21.5/rtc-dtls/src/lib.rs)
  和 [rtc-crypto](https://github.com/webrtc-rs/rtc/blob/v0.21.5/rtc-crypto/src/lib.rs)。
  原型需重放触发评估的场景，通过既有后端与浏览器互通、指纹验证、重复报文处理、
  密钥生命周期检查及独立安全评审，再决定是否发布。
- **SCTP 优化。** 若大消息持续阻塞其他流的小消息，优先评估协商 I-DATA 消息交错。
  若丢包回放显示尾包恢复时延受重传超时主导，再用相同负载对照 RACK、TLP 与首版恢复策略。
