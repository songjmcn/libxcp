# CHANGELOG

本文件记录 libxcp 的重要版本变更。格式参考
[Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循
[语义化版本](https://semver.org/lang/zh-CN/)。

## 2.0.0（未发布）

相对上一版本 **1.3.0** 的破坏性版本，包含两批破坏性变更：XCP V1.5 规范符合性
批次（`XcpMaster` 构造接口）与 A2L 单动态库改造（删除 DTO C ABI 中间层）。
协议侧工程支持范围升至 **XCP PL V1.3 / V1.4 / V1.5**，传输侧为 **XCP on
Ethernet TL V1.5**（IPv4 UDP 单播 + TCP）并提供 **TL V1.4** 兼容线路布局
（详见 README 版本声明与验证边界）。

### 破坏性变更

1. **`XcpMaster` 构造接口由 `XcpMasterOptions` 替换**
   （`include/libxcp/xcp_master.hpp`）。
   - 旧：`XcpMaster(transport, timeouts, event_listener)` 逐个位置参数；
     新：`explicit XcpMaster(std::unique_ptr<IXcpTransport> transport,
     XcpMasterOptions options = {})`。**旧三参调用形式不再隐式可用**。
   - `XcpMasterOptions` 聚合：`timeouts`、`event_listener`、
     `byte_order` / `address_granularity`（显式覆盖值，默认遵循对端 CONNECT
     上报）、`version_policy`、`autodetect_version`（默认 `true`）、
     `require_get_version`（默认 `false`）。后续新增能力不再改动构造签名。

2. **删除 liba2l DTO C ABI 中间层**。
   - 删除 `thirdparty/a2l-sdk/include/liba2l/liba2l_api.hpp`、
     `thirdparty/a2l-sdk/include/liba2l/liba2l_export.h`、
     `thirdparty/a2l-sdk/src/liba2l_export.cpp`、
     `thirdparty/a2l-sdk/src/dll_main.cpp`、`thirdparty/a2l-sdk/build-sdk.ps1`
     与 `thirdparty/a2l-sdk/a2lbridge/src/a2l_dto_map.hpp/.cpp`；
     `kLibA2lAbiVersion`（=12）运行时 ABI 版本校验一并移除。
   - A2L 能力改由 `libxcp_a2l` 直接公开 C++ API（`A2lBridge`、`IA2lDatabase`、
     `A2lMeasurementDatabase`、`EventBoundMeasurementDatabase` 等），
     解析与冻结全部进程内完成，不再经过跨 DLL C ABI。

3. **A2L 目标合并改名：下游只链 `libxcp::a2l`**。
   - 旧目标退役：`liba2l::liba2l`（SHARED，产物 `liba2l.dll` /
     `libliba2l.so` / `libliba2l.dylib`）、`libxcp::a2lbridge`（STATIC）、
     `libxcp_measurement_adapter`（STATIC）。
   - 新目标：`libxcp::a2l`（真实目标 `libxcp_a2l`，SHARED，唯一 A2L 动态库），
     PUBLIC 传播桥接层 + 适配层公开头路径与 C++20 接口。

4. **`ErrorCode` 枚举值位移**
   （`thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_result.hpp`）。
   - 删除 `ErrorCode::AbiMismatch`（原值 16）；`Internal` 由 **17 → 16**；
     `Ok`(0) ～ `IoError`(15) 不变，`ToString` 映射已同步。
   - 依赖枚举**数值**（持久化、跨模块传值）的代码必须重新映射；
     建议按枚举名分支，不要持久化数值。

5.   **③④ 运行时画像迁入核心测量子系统**。
   - 旧头 `thirdparty/a2l-sdk/adapter/include/a2l/measurement_runtime_profile.hpp`
     （命名空间 `calmcar::xcp`）删除；新头
     `include/libxcp/measurement/measurement_runtime_profile.hpp`
     （命名空间 `calmcar::xcp::measurement`）。
   - `MeasurementRuntimeProfile`、`A2lEventMetadata`、
     `BuildMeasurementRuntimeProfile`、`ApplyMeasurementRuntimeProfile`
     迁入核心，校验顺序与错误文案逐条保留；核心保持 A2L-free。
   - adapter 只保留 ①② 适配（`A2lMeasurementDatabase`、
     `EventBoundMeasurementDatabase`），不再链接核心库（仅 PRIVATE 引核心公开头）。

6. **单动态库架构与导出面收口**。
   - 桥接层 + 适配层改为 OBJECT 库（C++20），与上游 a2l 静态库（C++23）、
     uchardet 一并吞入唯一 A2L 动态库 `libxcp_a2l`；
     Boost.locale/filesystem/process PRIVATE 链接。
   - 仅 `LIBXCP_A2L_API` 标注符号导出（新导出头
     `thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_export.h`）；
     Boost / uchardet / 上游 / 旧 DTO / 核心符号一律不导出
     （非 MSVC hidden visibility；macOS `-unexported_symbols_list`；
     Linux `--exclude-libs,ALL` + 导出白名单 version script）。
   - 上游 C++23 依赖只在 `libxcp_a2l` 内部消化，主树与下游保持 **C++20**。

### 迁移指引（1.3.x → 2.0.0）

**CMake 链接**

```cmake
# 旧：桥接静态库 + 适配静态库（运行期还需 liba2l 动态库）
target_link_libraries(app PRIVATE libxcp::a2lbridge libxcp_measurement_adapter)

# 新：唯一 A2L 动态库（PUBLIC 自带头路径与 C++20 接口）
target_link_libraries(app PRIVATE libxcp::a2l)
```

**运行期分发**：A2L 场景只需分发唯一动态库（`OUTPUT_NAME xcp_a2l`）——
Windows `xcp_a2l.dll`、Linux `libxcp_a2l.so`、macOS `libxcp_a2l.dylib`。
删除旧的 liba2l 运行期复制步骤，改为复制 `$<TARGET_FILE:libxcp::a2l>`。
注意：Boost 符号虽不再从 `libxcp_a2l` 导出，若链接的是**动态 Boost**
（如 CI 口径），Boost 运行库仍需随库分发并可被加载。

**头文件与命名空间**

| 旧 | 新 |
|---|---|
| `<liba2l/liba2l_api.hpp>`（DTO C ABI） | `<libxcp/a2l/a2l_bridge.hpp>`、`<libxcp/a2l/ia2l_database.hpp>` 等桥接公开头 |
| `<a2l/measurement_runtime_profile.hpp>` | `<libxcp/measurement/measurement_runtime_profile.hpp>` |
| `calmcar::xcp::A2lEventMetadata` 等 ③④ 符号 | `calmcar::xcp::measurement::A2lEventMetadata` 等 |

适配层公开头 `<a2l/a2l_measurement_database.hpp>`、
`<a2l/event_bound_measurement_database.hpp>` 路径不变。

**`XcpMaster` 构造**

```cpp
// 旧（1.3.x）
calmcar::xcp::XcpMaster master(std::move(transport), timeouts, listener);

// 新（2.0.0）
calmcar::xcp::XcpMasterOptions options;
options.timeouts = timeouts;
options.event_listener = listener;
calmcar::xcp::XcpMaster master(std::move(transport), options);
```

**错误处理与 ABI 校验**：删除 `ErrorCode::AbiMismatch` 分支；不再传
`kLibA2lAbiVersion`、不再有运行时 ABI 版本握手（单库同工具链编译，
无跨 DLL ABI 版本税）。

### 保持不变

- 核心静态库目标 `libxcp::libxcp`（产物 `libxcp.a` / `libxcp.lib`）与
  命名空间 `calmcar::xcp`；核心保持 A2L-free。
- v1.0 子面 `include/libxcp/daq/`、`include/libxcp/measurement/` 既有接口
  不变（measurement/ 新增运行时画像头为非破坏性新增）。
- 质量门禁：`A2lIsolation`（S1' + S2 三模式）与新增 `A2lExportSurface`
  导出面门禁守护上述红线（内部质量设施，非公开 API）。
