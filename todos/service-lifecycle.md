# 服务生命周期

2026-12-30 收缩[路线图第 3 项](xpp-roadmap.md#下一阶段)。本轮覆盖进程内的
信号监听、多服务启动与退出、配置及证书热更新。[进程级无损升级](process-hot-restart.md)
已单列为后续项目。

## 已观察到的退出行为

macOS 上对 [HTTP 压测服务](../libxpp/bench/http/echo_server.cpp) 进行独立进程复测。
每次启动 1 个 worker，验证三个 HTTP 响应后，交替发送 SIGINT 和 SIGTERM。
Runtime Builder 迁移前后使用相同的 C++20 Release 参数与 C 库。每版各 250 次
SIGINT 均正常退出，250 次 SIGTERM 中各有 5 次直接由信号终止。修复后的单 worker
复测中，两种信号各 250 次均正常退出，1,500 次响应及 500 次端口重绑通过。
见[信号送达顺序和回归](../issues/event-signal-shutdown.md)。

## 验收

- [x] [异步信号](../libxpp/xpp/signal.h)支持独立订阅、重复通知和跨线程撤销。
  [示例](../libxpp/examples/shutdown.h)持有订阅直到排空结束。
- [x] [服务组](../libxpp/xpp/service/group.h)通过任务作用域等待清理。
  [HTTP、gRPC 和后台任务联测](../libxpp/xpp/grpc/lifecycle_test.cpp)覆盖就绪、
  在途请求完成、部分启动失败回滚和端口重绑。[虚拟时钟测试](../libxpp/xpp/service/group_test.cpp)
  检查启动与排空期限、提前退出和首个错误的保留。
- [x] [进程内配置示例](../docs/libxpp/service.md#service-lifecycle)收到 SIGHUP 后
  先验证再发布，读取或验证失败时沿用原值。[TLS 重载测试](../libx/x/net/tls_reload_test.cpp)
  验证证书与密钥匹配、信任配置继承、失败回滚和新旧连接各自的配置寿命。
