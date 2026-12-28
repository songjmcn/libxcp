# XcpliteIntegration Windows DLL Discovery 修复记录

## 问题

MSBuild/Ninja 构建期，CMake 的 `gtest_discover_tests(XcpliteIntegration ...)`
会在构建后执行 `XcpliteIntegration.exe`，用于枚举 GoogleTest 用例。

此前 `XcpliteIntegration` 的运行时 DLL 复制注册在测试目录末尾的目标循环中，
晚于 `gtest_discover_tests` 注册发现命令，可能导致发现命令先于 DLL 复制执行。
Windows 找不到 `libxcp_a2l.dll` 时进程返回 `0xc0000135`。

## 修复

- 在 `gtest_discover_tests(XcpliteIntegration ...)` 前直接注册
  `XcpliteIntegration` 的 `POST_BUILD` DLL 复制命令。
- 从末尾聚合目标循环中移除 `XcpliteIntegration`，避免重复或晚序复制。

修复只调整构建期运行时依赖排序，不跳过、不删除或削弱任何测试。

## 验证

- 已检查补丁仅修改 `tests/CMakeLists.txt`，且未改变测试断言、用例、阈值或 CI 步骤。
- 当前执行环境未安装 CMake/Ninja，且未获准安装构建工具，因此无法在本地完成重编译验证。
