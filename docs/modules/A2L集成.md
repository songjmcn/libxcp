# A2L 集成（libxcp_a2l 单动态库）

> 归属：`thirdparty/a2l-sdk/`（A2L 栈为必编组件，无开关）
> 本文档描述 A2L 描述文件的加载、桥接与核心适配。

## 1. 模块定位

核心库与测量路径不依赖 A2L（隔离门禁保证主库不知道 A2L 栈存在）；但 A2L 栈
本身随主工程**无条件构建**。A2L 接入由**唯一一个动态库** `libxcp_a2l`
（`libxcp::a2l` 别名）承载，库内三层合并、依赖方向单向：

```text
libxcp 核心 (IMeasurementDatabase 窄接口)
    ↑  thirdparty/a2l-sdk/adapter/A2lMeasurementDatabase   ← 核心↔桥接层唯一接触点
    ↑  a2lbridge 语义适配层（A2lBridge / IA2lDatabase）
    ↑  上游 a2llib（静态库，PRIVATE 链入）
libxcp_a2l —— A2L 场景唯一动态库（SHARED，libxcp::a2l）
```

- 旧的 `liba2l.dll`（DTO API 中间层 + `kLibA2lAbiVersion` ABI 版本税）与
  `liba2l_export.cpp` 已删除；桥接层 / 适配层不再有中间 DTO 边界，直接消费
  上游 a2l 与领域快照。
- 桥接层（`libxcp_a2lbridge`）与适配层（`libxcp_measurement_adapter`）都是
  **OBJECT 库**，对象文件与上游 a2l 一起被 `libxcp_a2l` SHARED 吞入；
  adapter 只 PRIVATE 引入核心公开头（不链接核心库，导出面零核心符号）。
- 适配器依赖核心窄接口，因此定义在 SDK 的可选子模块位置：`thirdparty/a2l-sdk/CMakeLists.txt`
  以 `if(TARGET libxcp)` 守卫 `add_subdirectory(adapter)`，主树构建时必编。
- ③④ 运行时取证函数（原 adapter 的 `MeasurementRuntimeProfile`）已迁入核心
  measurement 子系统：`include/libxcp/measurement/measurement_runtime_profile.hpp`
  + `src/measurement/measurement_runtime_profile.cpp`（核心不依赖 A2L）。

边界纪律（`tests/a2l_isolation_check.cmake` ctest 门禁 `A2lIsolation`）：

- **S1'**：桥接层 + adapter 的**公开头**（`a2lbridge/include`、`adapter/include`）
  内 `#include <a2l/` 与 `#include <boost/` 命中数必须 == 0（上游 a2llib /
  Boost 头只允许出现在 SDK 的 `src/` 内部；公开头必须自足）
- **S2**：主树 `include/` 与 `src/` 内 `liba2l` / `a2lbridge` /
  `calmcar::xcp::a2l` 命中数必须 == 0（主库不得知道 A2L 栈存在）

## 2. 组成

| 组件 | 位置 | 职责 |
|---|---|---|
| 唯一动态库 `libxcp_a2l` | `thirdparty/a2l-sdk/CMakeLists.txt`，target `libxcp_a2l` / ALIAS `libxcp::a2l` | A2L 场景唯一需要分发的动态库；桥接 + 适配 + 上游 a2l + Boost 整体吞入，PUBLIC 自带头路径与 C++20 接口 |
| 适配器 `A2lMeasurementDatabase` / `EventBoundMeasurementDatabase` | `thirdparty/a2l-sdk/adapter/`（`include/a2l` + `src`），target `libxcp_measurement_adapter`（OBJECT） | 把桥接层 `IA2lDatabase` 包装为核心 `IMeasurementDatabase`；只做 `Find`（符号→`MeasurementSymbolInfo`）与 `ToPhysical`（换算委托桥接库）两件事，**不实现任何换算/AG 逻辑**；事件绑定适配器把测量事件通道绑定到显式候选 |
| 桥接层 `libxcp_a2lbridge` | `thirdparty/a2l-sdk/a2lbridge/`，target `libxcp_a2lbridge`（OBJECT） | 语义适配：`A2lBridge` 门面（Load/LoadAsync、不可变快照）、装载器 `A2lLoader`、`a2l_mapping` 单快照映射层、`IA2lDatabase` 查询、CompuMethod 求值、DAQ Layout、IF_DATA XCP、RecordLayout、结构体布局 |
| A2L 栈构建工程 | `thirdparty/a2l-sdk/` | 主树 `add_subdirectory` 直接编译（uchardet 桩 → 上游 a2l → a2lbridge/adapter → `libxcp_a2l`），Boost 由根 CMakeLists.txt 自动发现 |

### 导出宏

新公开头 `thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_export.h` 定义
`LIBXCP_A2L_API`：Windows 下库内（`LIBXCP_A2L_BUILDING_DLL`）为
`__declspec(dllexport)`、消费方为 `dllimport`；非 MSVC 为
`__attribute__((visibility("default")))`。库隐藏默认符号可见性（上游 a2l 目标
同样设为 hidden，Boost/uchardet 用链接器隐藏清单挡在导出面外），只有公开头里
标注 `LIBXCP_A2L_API` 的接口才导出：`A2lBridge` 成员、`EvaluateToPhysical` /
`EvaluateFromPhysical` / `ConvertForward` / `ConvertInverse`、
`CheckRecordLayoutExecutable`、`ToString`、`ComputeElementAddress` /
`CountElements`、两个适配数据库类及其 typeinfo/vtable。

## 3. 关键接口

### `A2lMeasurementDatabase`（适配器）

```cpp
const a2l::A2lBridge* bridge;               // Load 成功后
A2lMeasurementDatabase adapter(*bridge->Database());
MeasurementSession session(adapter);
```

持有对 `IA2lDatabase` 的 const 引用（非拥有），Bridge/数据库生命周期须长于
适配器；不可拷贝。

### `A2lBridge`（桥接层门面，`libxcp/a2l/a2l_bridge.hpp`）

- `Load`/`LoadAsync` 管理上游文档/快照生命周期并发布不可变快照；
  `Database()`/`XcpInfo()` 在快照发布后才可用（加载中 `NotReady`）
- `LoadOptions`：`module_information_only`、`require_if_data_xcp`、
  `active_module`（多 MODULE 时消歧）、`allow_include_outside_root`
  （默认禁止 /include 越出主 A2L 目录，循环 include 与深度 >32 一律拒绝）
- `CompareWithRuntime`：A2L 声明值与 Slave 运行时值差异比对（B-16）

### `IA2lDatabase`（只读查询视图）

`Find`（`module::name` 精确 / 裸名唯一）、`Search`（大小写无关通配符 `*`/`?`）、
`Count`、`ByteSizeOf`（B-1 口径不除 AG）；不可变快照，可并发只读访问。

### 运行时画像（核心 measurement 子系统）

`BuildMeasurementRuntimeProfile(XcpMaster&, std::span<const A2lEventMetadata>)` 与
`ApplyMeasurementRuntimeProfile(MeasurementSession&, const MeasurementRuntimeProfile&)`
现在声明在 `include/libxcp/measurement/measurement_runtime_profile.hpp`，只链接核心
即可使用；`A2lEventMetadata` 字段不变（`name/short_name/channel/time_cycle/
time_unit/type/max_daq_list`）。

## 4. 构建与测试

```bash
# A2L 栈必编，常规配置即可（需本机 Boost 可用，自动发现；或显式 -DBoost_DIR）
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release
cmake --build cmake-build-release
```

`build-sdk.ps1` 独立 SDK 入口已删除；`thirdparty/a2l-sdk` 只作为主树必编子目录。

测试（见 `tests/CMakeLists.txt`）：`a2l_gen`（Python 黄金样本 fixture）→
`A2lSmoke`、`A2lGolden`（黄金回归 T1~T8）、`A2lE2E`（端到端）、
`MeasurementAdapterTest`、`MeasurementRuntimeProfileTest`（核心侧 ③④，只链核心）、
`ParseLargeFileUnderBudget`（性能基线）、`A2lIsolation`（隔离门禁）、
`A2lExportSurface`（导出面门禁：dumpbin /EXPORTS、nm -gU、nm -D --defined-only）。

设计文档：`code-plan/A2L_集成_a2llib选型与适配层详细设计_R4.md`、
`code-plan/A2L_CMake最小开发验证集_R4.md`；
单动态库改造记录：`code-plan/A2L_单动态库改造_实施记录.md`。
