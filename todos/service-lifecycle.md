# 服务生命周期与无损升级

2026-12-29 待办。[路线图第 3 项](xpp-roadmap.md#下一阶段)。下次调整信号监听、
服务关停或部署升级时，从单 worker 的 HTTP 服务退出行为开始。

## 已观察到的退出行为

macOS 上对 [HTTP 压测服务](../libxpp/bench/http/echo_server.cpp) 进行独立进程复测。
每次启动 1 个 worker，验证三个 HTTP 响应后，交替发送 SIGINT 和 SIGTERM。
Runtime Builder 迁移前后使用相同的 C++20 Release 参数与 C 库。每版各 250 次
SIGINT 均正常退出，250 次 SIGTERM 中各有 5 次直接由信号终止。原因待定位。

## 验收

- [ ] 将[示例的信号处理](../libxpp/examples/shutdown.h)提炼为可复用的异步监听。
  验证注册、并发通知、重复信号、撤销和关停期间的回调生命周期，记录退出码与排空结果。
- [ ] 结合[伴随服务](../docs/libxpp/promise/structured.md#companion-services)和
  [HTTP 排空](../docs/libxpp/http/server.md#graceful-shutdown)统一多服务启动、就绪、
  停止接收、限时排空和清理。覆盖部分启动失败、配置及 TLS 证书热更新失败。
- [ ] 先在持续 HTTPS 流量下交接 TCP 监听器。新进程就绪后旧进程排空，启动失败时
  旧进程继续接收。检查请求丢失、重复处理、响应完整性、P99、端口和子进程回收。
  验证进程异常退出后的恢复，再单独评估 QUIC 会话的归属。
