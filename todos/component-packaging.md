# 模块化与独立发行

2026-12-29 待办。[路线图第 1 项](xpp-roadmap.md#下一阶段)。接入独立工程或增加
[数据库驱动](async-database-clients.md)等可选依赖时，先验证仅使用 Runtime 的工程。

## 现状

在 macOS 上通过 `add_subdirectory` 构建[行数统计示例](../libxpp/examples/runtime.cpp)，
使用 Release、C++11、`-fno-exceptions`，关闭测试、Tracing 和模拟。
[xpp_base](../libxpp/xpp/CMakeLists.txt) 使程序直接链接了 9 个项目动态库。
将同一个目标文件仅与 `xbase` 重新链接，两次均正确统计了 90,000 个换行。
禁止查找 nghttp2 时，即使关闭 TLS，[HTTP 配置](../libx/x/http/CMakeLists.txt)仍会失败。
启用 OpenSSL 时，[P2P](../libx/x/p2p/CMakeLists.txt) 还要求 usrsctp。

## 验收

- [ ] 让组件选择同时控制配置、依赖查找、编译和链接。保留现有 `x`、`xpp` 聚合入口。
  先用 Runtime、HTTP、P2P 三组独立工程检查实际依赖，覆盖静态库与动态库。
- [ ] 安装公开头文件、库、带命名空间的 CMake 目标和版本信息。将安装目录搬到新位置，
  让仓库外的工程通过 `find_package(x CONFIG REQUIRED COMPONENTS runtime)` 找到
  `xpp::runtime`。验证 C99、C++11 和 C++20，检查异常、fiber 和 tracing 的编译配置。
- [ ] 在干净环境复查缺少可选依赖时的配置结果、安装产物、构建耗时和程序依赖。
  用同一个外部工程验证发行包，再评估 vcpkg 和 Conan 接入。
