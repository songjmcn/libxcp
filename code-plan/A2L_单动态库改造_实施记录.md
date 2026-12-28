# A2L 单动态库改造 实施记录（WP0–WP5）

日期：2026-12-26（2026-12-27 续跑）　　状态：**实施完成**（macOS Apple clang、Windows MSVC 14.44、Linux GCC 11.4 本地全量验证均绿，见 §8.4；CI 待用户推送后触发）

依据：会话内已获批的《libxcp A2L 单动态库改造方案》（含 Step 0 探针门禁结论：三平台
`liba2l_export.cpp` + 22 个上游头以 C++20 编译均通过；唯一 C++23 依赖在上游
`thirdparty/a2llib/src/a2lscanner.cpp:472` 的 `std::string::contains`，本次不动该文件）。

## 1. 结论

- DTO API 中间层（`include/liba2l/liba2l_api.hpp` 1015 行 + `src/liba2l_export.cpp`
  2312 行 + `dll_main.cpp` + `kLibA2lAbiVersion` ABI 版本税）已删除。
- 桥接层（a2lbridge）+ 适配层（adapter）+ 上游 a2l / Boost 合成**唯一 A2L 动态库**
  `libxcp_a2l`（ALIAS `libxcp::a2l`），下游只需链接 `libxcp::a2l` + 公开头。
- ③④ 运行时取证函数（`MeasurementRuntimeProfile`）从 adapter 迁入核心 measurement
  子系统（A2L-free）；adapter 只保留 ①② 适配（`A2lMeasurementDatabase`、
  `EventBoundMeasurementDatabase`），且不链接核心库，仅 PRIVATE 引核心公开头。
- 门禁：`A2lIsolation` 升级为 S1' + S2 三模式；新增 `A2lExportSurface` 导出面门禁。
- 实测：clean Release 全量构建 + 全量 ctest 通过；详细数字见 §4。

## 2. 工作包与变更清单

### WP0 基线

- 基线：clean Release（`cmake --build cmake-build-release --target clean` → `-j 4`）
  构建 439 target 成功；全量 ctest **1530 passed / 0 failed**（416.81 s）。

### WP1 ③④ 迁入核心

| 变更 | 路径 |
|---|---|
| 新增运行时画像公开头（81 行，CRLF，中文 doxygen） | `include/libxcp/measurement/measurement_runtime_profile.hpp` |
| 新增核心实现（174 行，CRLF）：`BuildMeasurementRuntimeProfile` / `ApplyMeasurementRuntimeProfile`、`MeasurementRuntimeProfile`、`A2lEventMetadata`、`ProfileError`、`kXcpliteUnitNanoseconds`（校验顺序与错误文案逐条保留） | `src/measurement/measurement_runtime_profile.cpp` |
| adapter 拆分：`EventBoundMeasurementDatabase` 移入独立头/源（原 `measurement_runtime_profile.hpp/.cpp` 删除） | `thirdparty/a2l-sdk/adapter/include/a2l/event_bound_measurement_database.hpp`、`.../src/event_bound_measurement_database.cpp` |
| 核心 CMake 加源、adapter CMake 换源 | `CMakeLists.txt`、`thirdparty/a2l-sdk/adapter/CMakeLists.txt` |
| 新测试（7 个原 ③④ 用例迁入，断言不改；只用核心 `EmptyMeasurementDatabase` fake，不依赖 A2L 动态库） | `tests/measurement_runtime_profile_test.cpp`、`tests/CMakeLists.txt`（新增 `MeasurementRuntimeProfileTest`） |
| 调用点改名/换头（共 5 处 + 示例/工具）：`A2lEventMetadata` → `calmcar::xcp::measurement::…`、include 改 `libxcp/measurement/measurement_runtime_profile.hpp` | `tools/xcp_master/main.cpp`、`tests/xcp_slave_demo_integration_test.cpp`、`tests/xcp_master_connection_controller_test.cpp`（第 5 个调用点，现用 `a2l/event_bound_measurement_database.hpp`）、`examples/measurement_demo/measurement_demo.cpp`、`examples/xcp_integration_demo/xcp_integration_demo.cpp` |

### WP2 去 DTO 中间层

- 删除：`thirdparty/a2l-sdk/include/liba2l/liba2l_api.hpp`、`liba2l_export.h`、
  `thirdparty/a2l-sdk/src/liba2l_export.cpp`、`src/dll_main.cpp`、`build-sdk.ps1`、
  `a2lbridge/src/a2l_dto_map.cpp/.hpp`。
- 新增装载器（`a2l_loader.hpp` 952 行 / `.cpp` 336 行）：include 编排与 B-18 链/错误
  通道/进度/Load/LoadAsync/模块选择、`BuildSnapshots` 等；`u8path` 原用法保留（局部 pragma）。
- 新增映射层（`a2l_mapping.hpp` 911 行 / `.cpp` 1789 行）：把原 DTO 构建器与
  `a2l_dto_map.cpp` 合并为单快照映射层；原匿名 namespace 构建器归入
  `calmcar::xcp::a2l::detail`，在 `a2l_mapping.hpp` 声明供 loader 调用。
- `a2l_database_impl.{hpp,cpp}`、`if_data_xcp_impl.cpp`、`daq_layout_impl.cpp`、
  `structure_layout.{hpp,cpp}` 改用领域快照/新头。
- 删除 `ErrorCode::AbiMismatch`（枚举数值位移：`Internal` 17 → 16），同步
  `a2l_result.hpp` / `a2l_result.cpp` 的 `ToString` 与映射。
- `tests/a2l_smoke_test.cpp` 改写为 `A2lBridge` 公开 API；ABI 专用用例删除，
  换成错误路径 / include 链例；`tests/CMakeLists.txt` 增加 `A2L_DATA_DIR` 编译定义。
- 隔离门禁改为 S1'：`tests/a2l_isolation_check.cmake` 扫描桥接+adapter **公开头**
  （只允许 src 内包含上游头），新增必传变量 `A2L_ADAPTER_INCLUDE_DIR`；
  `tests/CMakeLists.txt` 传入。

### WP3 唯一动态库 `libxcp_a2l`

- `thirdparty/a2l-sdk/a2lbridge/CMakeLists.txt`、`adapter/CMakeLists.txt`：`STATIC` → `OBJECT`，
  目标级 `cxx_std_20`；adapter 不再链接核心（仅 PRIVATE include `include/`）。
- `thirdparty/a2l-sdk/CMakeLists.txt`：新增 `libxcp_a2l` SHARED（`$<TARGET_OBJECTS:a2lbridge,adapter>` +
  上游 `a2l` 静态库），`ALIAS libxcp::a2l`；PRIVATE 链 `a2l` + `Boost::locale/filesystem/process`；
  自建 PUBLIC include（a2lbridge/include + adapter/include）与 `cxx_std_20` 接口；
  `LIBXCP_A2L_API` 导出宏；非 MSVC `-fvisibility=hidden -fvisibility-inlines-hidden`；
  `a2l` 目标设 hidden；macOS `-unexported_symbols_list`、Linux `--exclude-libs,ALL`
  屏蔽 Boost/uchardet（Linux 另加导出白名单 version script，见 §8.4）。
- 新导出头 `thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_export.h`；在 5 个公开头
  （`a2l_bridge.hpp`、`a2l_result.hpp`、`a2l_types.hpp`、`compu_method.hpp`、
  `record_layout.hpp` 的 `EvaluateToPhysical`/`EvaluateFromPhysical`/`ConvertForward`/
  `ConvertInverse`/`CheckRecordLayoutExecutable`/`ComputeElementAddress`/`CountElements`/
  `ToString`）与 adapter 两个公开头标注 `LIBXCP_A2L_API`。
- 全部 tests / examples / tools 由旧目标改链 `libxcp::a2l`；19 个运行期复制
  `POST_BUILD`（tests 12 + examples 6 + tools 1）恢复并指向
  `$<TARGET_FILE:libxcp::a2l>`；根 CMakeLists 注释与目标说明同步。
- 删除 `thirdparty/a2l-sdk/build-sdk.ps1`。

### WP4 门禁

- `A2lIsolation`：S1'（仅桥接 + adapter 公开头，禁 `#include <a2l/`、`<boost/`）+ 原三模式 S2 不变。
- 新增 `A2lExportSurface`（`tests/a2l_export_surface_check.cmake` 166 行 + 注册）：
  Windows `dumpbin /EXPORTS`、macOS `nm -gU`、Linux `nm -D --defined-only`；
  白名单仅 `LIBXCP_A2L_API` 标注符号，黑名单 Boost / uchardet / a2lFlexLexer / liba2l /
  DTO / 上游类 / 核心 `MeasurementSession`/`MeasurementPlanner`/`XcpMaster`。
- 既有 A2L 用例除 smoke / ③④ 外断言零改动。

### WP5 文档

- `docs/modules/A2L集成.md`（按单动态库重写）、`构建系统.md`、`测试.md`、
  `第三方依赖.md`、`示例程序.md`、`代码结构总览.md`、`测量子系统.md`；
  `README.md`（保持 CRLF）、`docs/architecture/03-a2l-module.md`、
  `docs/architecture/00-system-overview.md`（文本）、`docs/API_说明.md`、
  `docs/XCP_调用_QuickStart.md`。
- 本记录。

## 3. 关键接口 / 路径

- 唯一动态库：`thirdparty/a2l-sdk/CMakeLists.txt` 的 target `libxcp_a2l`（ALIAS `libxcp::a2l`）。
- 装载器：`thirdparty/a2l-sdk/a2lbridge/src/a2l_loader.hpp`（`A2lLoader`，含 `Load/Progress/BuildSnapshots`）。
- 映射层：`thirdparty/a2l-sdk/a2lbridge/src/a2l_mapping.{hpp,cpp}`。
- 导出头：`thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_export.h`（`LIBXCP_A2L_API`）。
- 核心运行时画像：`include/libxcp/measurement/measurement_runtime_profile.hpp`
  （`MeasurementRuntimeProfile`、`A2lEventMetadata`、`BuildMeasurementRuntimeProfile`、
  `ApplyMeasurementRuntimeProfile`）。
- 门禁：`tests/a2l_isolation_check.cmake`（S1'/S2）、`tests/a2l_export_surface_check.cmake`。

## 4. 测试与门禁结果（macOS Apple clang，Release）

| 阶段 | 结果 |
|---|---|
| WP0 基线 clean Release 构建 | 成功（439 target） |
| WP0 基线全量 ctest | **1530 passed / 0 failed**（416.81 s） |
| WP1 `MeasurementRuntimeProfileTest` | 通过（只链核心） |
| WP2/WP3 构建（含修订后） | 成功（`BUILD_EXIT=0`） |
| `A2lIsolation` / `A2lExportSurface` | 2/2 通过（独立运行） |
| WP4 最终 clean Release 全量构建 | 见下方「最终回归」 |

最终回归（全部改动完成后 clean Release 全量构建 + 全量 ctest）：

- `cmake --build cmake-build-release --target clean` → `cmake --build cmake-build-release -j 4`：**BUILD_EXIT=0**（440 target）。
- `ctest --test-dir cmake-build-release -C Release --output-on-failure`：**100% tests passed, 0 tests failed out of 1531**（417.48 s，`CTEST_EXIT=0`）。
- 期间 `A2lIsolation`（#1493 Passed）与 `A2lExportSurface`（#1494 Passed）均绿；
  7 个迁入核心的运行时画像用例（`MeasurementRuntimeProfile.*` + `DaqRuntimeProfiles.*`）全部 Passed。
- 对比基线：基线 1530 passed / 0 failed → 最终 1531 passed / 0 failed（原 adapter 侧 ③④ 7 例迁入核心侧
  测试目标，另新增导出面门禁；总计数变化含 smoke 用例调整）。

## 5. R4 决策演进（DTO API → 桥接/adapter 公开 API）

1. **原设计**：上游 a2llib → `liba2l.dll`（DTO API 中间层 + `kLibA2lAbiVersion` ABI 版本税）
   → a2lbridge 静态库 → adapter 静态库 → libxcp 核心；下游需分发 2 个 DLL 并依赖 DTO ABI。
2. **R4 决定**：删除 DTO 中间层与 ABI 版本税；桥接层 + adapter 与上游 a2l 合并为
   唯一 A2L 动态库 `libxcp_a2l`，直接对下游公开桥接层/adapter 的 C++ 接口
   （`A2lBridge`、`IA2lDatabase`、`A2lMeasurementDatabase` 等）。理由：
   - Step 0 三平台探针门禁证明上游解析在 C++20 下可编（唯一 C++23 依赖在
     `a2lscanner.cpp:472`，属 .cpp 内部），DTO 层的"C++23 隔离"职责不再必要；
   - DTO 是纯内部中间层，每加字段要动 DTO/ABI 与两处代码，净收益为负；
   - 单 DLL + 公开头降低下游分发/版本组合成本。
3. **连带决策**：
   - 依赖核心符号的 ③④ `MeasurementRuntimeProfile` 迁入核心 measurement 子系统
     （核心 A2L-free 不变）；adapter 留 ①②（A2lMeasurementDatabase /
     EventBoundMeasurementDatabase）。
   - 桥接层/adapter 改 OBJECT 并入 `libxcp_a2l`；因 OBJECT 不传播 usage requirements，
     `libxcp_a2l` 自建 PUBLIC include + `cxx_std_20` 接口（上游 a2l 仍 C++23）。
   - adapter 不链接核心，仅 PRIVATE 引核心公开头；导出面门禁断言零核心符号。
   - 非 MSVC 用 hidden visibility + 链接器屏蔽（Boost/uchardet）收窄导出面；
     仅 `LIBXCP_A2L_API` 标注的符号可导出。
   - `ErrorCode::AbiMismatch` 随 ABI 税一并删除（`Internal` 17 → 16）。
   - 隔离门禁由 S1（全桥接层禁上游头）收窄为 S1'（只约束桥接 + adapter 公开头）。
4. **权衡 / 遗留**：架构图 `docs/architecture/diagrams/*.mmd|svg` 未重新生成（仍画旧目标）；
   净行数变化见 §6。

## 6. 净行数（`git diff --numstat` + 新增文件行数）

- tracked 修改：+631 / −5678；新增未跟踪源文件（核心画像 255、测试 422、导出面门禁 166、
  `a2l_export.h` 24、loader 1288、mapping 2700、event-bound 124）约 +4979。
- 合计净变化约 **−68 行**（含文档与门禁新增）。低于方案估算的 −1500～−2000：主要是
  `a2l_mapping.cpp` 1789 行 + 头 911 行来自 DTO 构建器与 `a2l_dto_map.cpp` 合并后
  **保留了逐条 B-1～B-20 语义注释与中文 doxygen**，未压缩注释；DTO 层的 ABI 版本
  机制与 `liba2l_export.cpp` 的重复编排已删除。
- 行尾：修改文件均保持原行尾（逐文件对比 HEAD 与工作区 CRLF/LF 一致）；曾出现
  `tools/xcp_master/main.cpp`、`adapter/CMakeLists.txt`、`tools/xcp_master/CMakeLists.txt`
  的行尾漂移，已恢复为原 CRLF。
- 未 commit / 未 push；`thirdparty/a2llib` 与 `thirdparty/XCPlite` 零改动。

## 7. 遗留 / 待办

- ~~Windows（MSVC 14.44）与 Linux（GCC 11.4）的 CI 全量验证待用户推送触发；本次只在
  macOS 实跑。~~ → 已在本地 Parallels Windows 11 VM + Docker Ubuntu 22.04 完成全量验证（见 §8.4）；
  CI 仍需用户推送触发（Windows CI 的 `chcp 65001` 缺口已补，见 §8.4）。
- ~~`docs/architecture/diagrams/*.svg` 仍是改造前的依赖图~~ → 已完成，见 §8.2。
- ~~`tests/CMakeLists.txt` 仍留有少量 "liba2l.dll" 的旧注释~~ → 已清零，见 §8.1。

## 8. 交付后收尾（lead 独立复核 + 清理，2026-12-26）

### 8.1 旧注释清零

- `tests/CMakeLists.txt` 8 处 "liba2l.dll / 旧目标语义" 注释改为单 DLL 口径
  （运行期复制 `libxcp_a2l`、`libxcp::a2l` PUBLIC 传播桥接/adapter 公开头与
  C++20 接口、`A2lLogStream` 未从 `libxcp_a2l.dll` 导出等）。
- 复核：`grep -c liba2l tests/CMakeLists.txt` = 0；LF 行尾保持；
  `cmake --build cmake-build-release` no-op（纯注释改动）。

### 8.2 架构图更新（6 张 .mmd 源 + .svg 重生成）

- `build-targets.mmd`：重写为 `libxcp_a2l SHARED`（ALIAS `libxcp::a2l`）吞入
  两个 OBJECT（C++20）+ 上游 a2l/Boost（C++23 静态 PRIVATE）；删除
  `core --> adapter` 旧边；POST_BUILD 复制指向 `libxcp_a2l`（tool/examples/tests）。
- `a2l-layers.mmd`：桥接/adapter 改为 OBJECT 并入 `libxcp_a2l` 子图；新增核心
  `MeasurementRuntimeProfile`（Build/Apply，A2L-free）与 adapter
  `EventBoundMeasurementDatabase`（事件绑定装饰器，包装内层数据库）。
- `a2l-runtime-classes.mmd`：新增 `EventBoundMeasurementDatabase`（实现并包装
  `IMeasurementDatabase`）与 `MeasurementRuntimeProfile`（核心运行时取证）两类及注释。
- `a2l-load-sequence.mmd`：参与者 `liba2l / 上游 a2l` → `上游 a2l（静态并入
  libxcp_a2l）`；新增 Note：解析与冻结全部进程内完成，无跨 DLL C ABI 中间层。
- `system-runtime.mmd`：A2L 接入子图改名「libxcp_a2l 单动态库」；`liba2l` 节点
  改为「上游 a2l 解析库 + Boost（C++23 静态 PRIVATE 吞入）」；核心新增
  `MeasurementRuntimeProfile` 节点（Apply 到 MeasurementSession）。
- `examples-testing.mmd`：A2L 测试组补 `A2lExportSurface`。
- 配套 alt 文本：`docs/architecture/00-system-overview.md`（构建目标图）、
  `docs/architecture/03-a2l-module.md`（分层图、运行时类图）同步更新。
- 渲染方式：工作区临时目录安装 `@mermaid-js/mermaid-cli`（系统 Chrome 作
  puppeteer executablePath，跳过 Chromium 下载），用仓库
  `diagrams/mermaid.config.json` 主题、白底重生成 6 张 SVG；渲染后临时目录已删除。
- 验证：6 张 SVG 均渲染成功且无 `liba2l` 旧字样；4 张（build-targets、
  a2l-layers、system-runtime、a2l-runtime-classes）另渲 PNG 目检，布局与中文正常。
- 行尾：6 张 .mmd 与 2 张 .md 均保持 LF（`docs/architecture/` 整体为未跟踪新目录）。

### 8.3 lead 独立复核结论（不依赖子代理自述）

- 应删 7 文件全部不存在；应增 12 文件全部就位；`libxcp_a2l SHARED` + ALIAS +
  OBJECT 合成结构属实；adapter 仅 `PRIVATE libxcp_a2lbridge`，不链核心。
- 核心新文件 S2 禁字样 0 命中；`thirdparty/a2llib` 子模块仍在 `4f60c72` 零改动。
- 导出面：`nm -gU libxcp_a2l.dylib` 无 Boost/uchardet/DTO/核心符号泄漏。
- 全量 ctest 记录 1530 passed / 0 failed；lead 重跑 A2L 相关子集
  `ctest -R "A2l|RuntimeProfile|MeasurementAdapter"` **99/99 passed**（24.5 s）。
- tracked numstat 无整文件增删（行尾未漂移）；构建 no-op（最新）。

### 8.4 双平台全量验证（Windows 11 VM + Linux Docker，2026-12-27）

上一轮因宿主休眠中断（Windows VM 被暂停、b2 写保护；Linux apt 直连海外源失败）。
本轮恢复（环境操作，未改仓库源码）：VM resume 后删除 Windows 上 b2 半成品 `C:\boost` 与
`bin.v2` 重跑 Boost；Linux 换 apt 源后在同一容器、同一 `/build` 卷继续。

环境：Windows 11（Parallels VM）MSVC 19.44.35214.0 / CMake 3.31.6-msvc6 / Ninja 1.12.1；
Docker `ubuntu:22.04` GCC 11.4.0 / CMake 3.22.1 / Ninja 1.10.1（容器 `libxcp-linux-verify`，
`/work` 只读挂载宿主仓库）。Boost 1.86.0 两平台均按 CI 同口径源码 b2 构建；
glog / googletest / ftxui 两平台均用，fmt 仅 Linux 用（GCC 11 无 std::format），
均以 `FETCHCONTENT_SOURCE_DIR_*` 指向宿主已有源码（版本不变）。

| 平台 | 构建 | ctest 结果 | 耗时 |
|---|---|---|---|
| Windows 11（MSVC） | 441 target，成功 | **100% tests passed, 0 failed out of 1523**，`CTEST_EXIT=0`，`WIN_VERIFY_EXIT=0` | 364.48 s |
| Linux（Ubuntu 22.04 / GCC 11.4） | 442 target，成功 | **100% tests passed, 0 failed out of 1523**，`CTEST_EXIT=0`，`LINUX_VERIFY_DONE` | 509.22 s |

测试口径与 CI 相同（`-E "XcpMasterRenderBenchTest|a2l_ui_perf_gen|a2l_perf_gen|ParseLargeFileUnderBudget"`）：
1532 项 → 排除 8 个性能项得 1524 项 → 其中 1 项 Disabled → 计 1523 项。macOS 旧数字 1530/1531 是
**未加 `-E`** 的全量（1532 项，1 项 Disabled，计 1531）；加同一条 `-E` 后 macOS 同为 1524 → 1523，三平台一致。
lead 独立复核：macOS 增量构建 no-op（version script 仅在 `elseif(UNIX)` 分支，APPLE 分支未变），
按同一 `-E` 重跑全量 ctest 亦 **1523/1523 通过**（414.01 s）；双平台日志末行标记、白名单与
`tests/a2l_export_surface_check.cmake` 的 11 个 token 逐一比对一致，CRLF/LF 行尾均未漂移。
平台专属用例互补：Windows 独有 `SnapshotTest.RejectsRootWithInheritOnlyEveryoneWrite`、
`SocketPlatformTest.ClassifiesWindowsUdpShutdownErrors`；POSIX 独有 `SnapshotTest.RejectsWorldWritableRootOnPosix`、
`XcpMasterWiring`。未运行项：Windows 有 3 项 `SnapshotTest`（`StagesReadableCopyOfSource`、
`CreatesDistinctFilesPerCall`、`DeletesSnapshotWhenGuardReleased`，因 Windows 上找不到「仅本人可写目录」而 GTEST_SKIP）、
两平台各 1 项 `AgIntegration/XcpMasterAgTest.ByteApiRequiresMultipleOfAg/Ag1_Cto8`（Skipped）、
`TcpStreamDecoderFinish.HeaderOnlyIsTruncated`（Disabled）。

本轮修复（均为验证/门禁问题，不改产品代码）：
1. Windows 中文诊断被控制台代码页重编码：CMake `execute_process` 在非 65001 代码页（936、1252 均复现）
   下把 xcp_master 的 UTF-8 stderr 再编码，导致 `XcpMasterToolConfigOption`、
   `XcpMasterToolTransportInference`、`LibxcpLogUnwritableDirectory` 3 项匹配中文诊断断言失败。
   `.verify-tmp/win_verify.bat` 在 ctest 前加 `chcp 65001 >nul` 后 3 项通过、全量转绿。
   已同步修复 `.github/workflows/msbuild.yml` 的 Test 步骤：在 ctest 前加 `chcp 65001 | Out-Null;`
   （pwsh 语法），避免推送后 Windows CI 复现。lead 已在 VM 内用同一命令复跑这 3 项，全部
   Passed（VM 未装 pwsh 7，以 Windows PowerShell 5.1 等价执行，该命令两者语法一致）；
   YAML 经解析合法、行尾保持 LF（+4 行）。
2. Linux 导出面门禁 52 个 libstdc++ 弱符号外露：`-fvisibility=hidden` 被 libstdc++ 的
   `_GLIBCXX_VISIBILITY(default)` 覆盖，`--exclude-libs,ALL` 只作用于静态库归档、管不到 OBJECT 库自身 .o。
   `thirdparty/a2l-sdk/CMakeLists.txt` 的 `elseif(UNIX)` 分支新增导出白名单 version script
   （`${CMAKE_CURRENT_BINARY_DIR}/libxcp_a2l_exports.map`：global 仅现有 11 个 `LIBXCP_A2L_API`
   接口 token + `local: *;`），并 `target_link_options(libxcp_a2l PRIVATE "-Wl,--version-script=…")`。
   修复后 `nm -D --defined-only` 由 96 → 44 个符号且全部命中白名单，`A2lExportSurface`（#1486）Passed。
3. 日志归档：`.verify-tmp/win-out/win_verify.failed1..3.log`、`.verify-tmp/linux-out/linux_verify.failed1..3.log`；
   成功日志为同目录 `win_verify.log` / `linux_verify.log`。

未 commit、未 push；`thirdparty/a2llib`、`thirdparty/XCPlite` 仍零改动。
