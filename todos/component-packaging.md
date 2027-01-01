# 模块化与独立发行

2026-12-30 已实现并在 macOS 和 Linux ARM64 验证。[路线图第 1 项](xpp-roadmap.md#下一阶段)。
组件清单、配置选项和打包命令见[使用指南](../docs/packages.md)。接入新的
[数据库驱动](async-database-clients.md)等可选依赖时，复查只使用 Runtime 的工程。

## 拆分前

在 macOS 上通过 `add_subdirectory` 构建[行数统计示例](../libxpp/examples/runtime.cpp)，
使用 Release、C++11、`-fno-exceptions`，关闭测试、Tracing 和模拟。
[xpp_base](../libxpp/xpp/CMakeLists.txt) 使程序直接链接了 9 个项目动态库。
将同一个目标文件仅与 `xbase` 重新链接，两次均正确统计了 90,000 个换行。
禁止查找 nghttp2 时，即使关闭 TLS，[HTTP 配置](../libx/x/http/CMakeLists.txt)仍会失败。
当时的 P2P 模块在启用 OpenSSL 时还要求 usrsctp。后续的 [RTC 实现](rtc-transport.md)内置 SCTP。

## 验收

- [x] 让组件选择同时控制配置、依赖查找、编译和链接。保留现有 `x`、`xpp` 聚合入口。
  先用 Runtime、HTTP、P2P 三组独立工程检查实际依赖，覆盖静态库与动态库。
- [x] 安装公开头文件、库、带命名空间的 CMake 目标和版本信息。将安装目录搬到新位置，
  让仓库外的工程通过 `find_package(x CONFIG REQUIRED COMPONENTS runtime)` 找到
  `xpp::runtime`。验证 C99、C++11 和 C++20，检查异常、fiber 和 tracing 的编译配置。
- [x] 在干净环境复查缺少可选依赖时的配置结果、安装产物、构建耗时和程序依赖。
  [验收脚本](../scripts/test-packages.sh)解压并移动发行包，再构建[独立工程](../cmake/consumer/CMakeLists.txt)。

## 验证记录

- 每个版本生成一个 `xpp-<version>.tar.gz`。发行包共用 `include/x` 和 `include/xpp`，
  原生库按 `lib/<平台>/<链接方式>` 分目录。将同一个包分别解压到 macOS ARM64 和
  Linux ARM64，两个平台都通过 Core、C99 和 Runtime 的验收，覆盖静态和动态链接。
  在消费工程中使用 `X_BUILD_STATIC` 选择链接方式。多平台打包命令见
  [合并构建](../docs/packages.md#combine-native-variants)。
- Core 和 Serde 的 32 个头文件逐个作为首个包含文件编译。C++11 通过 593 个用例，
  C++20 通过 596 个用例。独立程序在关闭异常和 RTTI 后完成二进制往返和跨翻译单元的
  自定义错误处理。
- 在离线 Linux ARM64 虚拟机上，禁用 OpenSSL、nghttp2、llhttp、usrsctp、PostgreSQL、
  pkg-config 和 GoogleTest 的查找。Runtime 仅构建 `xbase`，C++11 程序成功执行
  `block_on`。合并发行包前，一次全新配置到生成压缩包用时 0.94 秒，环境为 4 个虚拟 CPU、4 GiB 内存、
  GCC 16.2、CMake 4.4.5、Ninja、Release、静态库、3 个构建任务、关闭 Fiber。
- 完整 SDK 在两套系统均生成 15 个原生库。独立 C++11 和 C++20 工程创建 HTTP 客户端、
  P2P 连接，取得 PostgreSQL 和 MySQL 驱动并执行 SQLite 事务。macOS 另用 CMake 3.16.9
  验证旧版 PostgreSQL 查找模块只有客户端头文件时的接入。

当下游需要通过包管理器锁定传递依赖时，再评估 vcpkg 和 Conan 的组件映射。
