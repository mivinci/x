# WebRTC DataChannel 异步接口

应用包含 `<xpp/rtc.h>`，链接 `xpp::rtc`，通过 `PeerConnection::builder()` 创建连接。
默认配置可直接构建[独立回显示例](../../examples/rtc_echo.cpp) `xpp_rtc_echo`。
只需要 RTC 驱动和依赖时，用 `-DX_COMPONENTS='rtc;net'` 精简构建。
[使用手册](../../../docs/libxpp/rtc.md#build-and-run)包含本地双端示例、浏览器测试和旧接口迁移表。
[接口草案](../../../todos/rtc-transport.md#xpp-接口草案)记录状态、信令、背压和取消语义，
[执行计划](../../../todos/rtc-transport.md#执行顺序)给出实现与验收顺序。

- `IceTransport` 提供原生数据报，`PeerConnection` 和 `DataChannel` 提供 WebRTC 消息。
- [C99 协议栈](../../../libx/x/rtc/README.md#宿主驱动)采用 Sans-I/O。两个入口共用
  [xpp 驱动](../../../todos/rtc-transport.md#xpp-驱动)，负责接口枚举、DNS、UDP、
  TURN 所需的 TCP/TLS 连接、事件循环与定时器。绑定负责句柄所有权、`Promise`、
  `Stream`、背压和取消。
- 成员头直接包含所需依赖，`<xpp/rtc.h>` 只导出成员头。公共接口以 C++11 和关闭异常为基线。

驱动在所属循环串行提交输入和单调时间，取出待发报文并回报接纳结果。C 协议栈为每个
连接合并 ICE、TURN、DTLS 和 SCTP 的期限。驱动按最早期限唤醒，调用顶层
`HandleTimeout`，取走新报文和事件，再安排下一次唤醒。
两套 [DTLS 后端](../../../todos/rtc-transport.md#dtls-适配层)共用相同的 xpp 接口。
驱动根据[自研 SCTP](../../../todos/rtc-transport.md#自研-sctp) 的逐流额度释放事件唤醒写入者。
应用暂时停读时握手、检查和授权续期继续推进，恢复读取时主动领取积压的完整消息。

首个绑定验收用真实 UDP 重跑 C 层的双端直连场景。取消一次待定接收后，
下一次接收仍能取得完整的第一条数据报。

## 调用示例

以下是 C++11 调用样例。通过 `Runtime::block_on` 启动根任务，发起方在任务内创建连接和通道，提交 Offer，
同时驱动双向信令和文件传输。等待 `opened()` 期间，信令发送和接收都能推进。
`run_offer` 调用时完成本地提交，调用方随后驱动返回的 Promise。

```cpp
#include <utility>

#include <xpp/promise.h>
#include <xpp/rtc.h>

template <class Signaling, class Transfer>
xpp::Promise<xpp::rtc::Result<void>> run_offer(Signaling link, Transfer transfer) {
  using Done = xpp::rtc::Result<void>;

  auto built = xpp::rtc::PeerConnection::builder().build();
  if (!built) return xpp::resolve(Done(xpp::err, std::move(built).unwrap_err()));
  auto peer = std::move(built).unwrap();

  auto created = peer.create_data_channel("files");
  if (!created) return xpp::resolve(Done(xpp::err, std::move(created).unwrap_err()));
  auto files = std::move(created).unwrap();

  auto outbound = peer.local_signals();
  auto started  = peer.set_local_description();
  if (!started) return xpp::resolve(std::move(started));

  auto sending   = link.forward(std::move(outbound));
  auto receiving = link.receive_into(peer);
  auto work      = files.opened().and_then([files, transfer]() { return transfer(files); });
  return xpp::race(std::move(work), std::move(sending), std::move(receiving))
    .then([peer](Done result) {
      peer.close();
      return result;
    });
}
```

`Signaling` 和 `Transfer` 由应用提供。三个分支都返回 `xpp::Promise<xpp::rtc::Result<void>>`。
信令适配器在返回的 Promise 中按值保留套接字和会话句柄。`race` 先释放其余分支，再关闭会话。
业务确认和信令中断同时就绪时优先采用业务结果。

- `link.forward(stream)` 逐条转发本地信令，发送完本代的
  `EndOfCandidates` 后继续读下一轮。信令通道提前关闭时返回错误。
- `link.receive_into(peer)` 按序把远端信令交给下方的 `receive_signal`，向调用方传播错误。
  这份示例使用固定的发起方与应答方，双方同时发起时的回滚策略见[协商与信令](../../../todos/rtc-transport.md#协商与信令)。
- `transfer(files)` 通过 `send()` 和 `messages()` 收发文件，在对端确认完成后才返回成功。
  实际 Drop 保留建连期限，期限覆盖通道打开，传输阶段继续处理信令。

```cpp
#include <xpp/rtc.h>

xpp::rtc::Result<void> receive_signal(const xpp::rtc::PeerConnection &peer,
                                      const xpp::rtc::Signal         &signal) {
  auto applied = peer.apply_remote_signal(signal);
  if (!applied) return applied;
  if (signal.kind() == xpp::rtc::Signal::Kind::Offer) return peer.set_local_description();
  return xpp::ok;
}
```

应答方在接收远端信令前启动自己的本地信令转发，从 `incoming_channels()` 领取远端通道。
收到 Offer 时先应用它，再用 `set_local_description()` 生成并发布 Answer。只收到候选或
结束标记时更新对应的 ICE 代次。双方都只从 `local_signals()` 转发协议消息。

### 消息回显

下面的 C++20 函数接收一条已打开的通道。每次等待整条消息获本地接纳后再读下一条。
直接转交 `Message` 可以保留空文本与空二进制的区别。

```cpp
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc.h>

#if XPP_HAS_COROUTINES
xpp::Promise<xpp::rtc::Result<void>> echo(xpp::rtc::DataChannel channel) {
  auto messages = channel.messages();
  for (;;) {
    auto next = co_await messages.next_result();
    if (!next) co_return xpp::err(std::move(next).unwrap_err());
    XPP_IF_SOME(message, next.unwrap()) {
      auto sent = co_await channel.send(std::move(*message));
      if (!sent) co_return sent;
      continue;
    }
    co_return xpp::ok;
  }
}
#endif
```
