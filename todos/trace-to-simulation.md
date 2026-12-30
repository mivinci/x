# 从 Flight Recorder 快照复现故障

2026-12-29 待办。[路线图第 4 项](xpp-roadmap.md#下一阶段)。出现涉及多节点、
超时或取消的偶发故障时，优先选取有明确业务断言和可重建输入的案例。

首个案例已跑通。见[超时复现示例](../docs/libxpp/tracing.md#reproduce-an-rpc-timeout)。
示例手动设置夹具输入和虚拟延迟，使用现有报告和决策日志。

- [ ] 从[跨进程报告](../docs/libxpp/tracing.md#follow-a-request-across-processes)提取
  请求关系、进程内事件顺序、持续时间和截止条件。标明采样缺口与未知输入。
  各进程独立计时，用父子关系连接跨进程事件。
- [ ] 以一次下游延迟与上游取消相撞的请求为例。用测试夹具重建输入和初始状态，
  在[模拟器支持的范围](../docs/libxpp/promise/simulation.md#simulation-boundaries)内
  注入延迟、断连和重启，探索能触发同一业务断言的调度。
- [ ] 缩减触发条件并保存夹具、配置、种子和 `.xsim` 决策日志。用
  [严格重放](../docs/libxpp/promise/simulation.md#explore-and-replay)核对原始失败。
  修复后让回归用例验证业务断言，并区分调度分歧与断言失败。
