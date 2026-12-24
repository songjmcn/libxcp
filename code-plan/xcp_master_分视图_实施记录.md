# xcp_master 观测/可标定分视图 · 实施记录

> 日期：2026-12-24；对应设计：[xcp_master_观测标定分视图_设计方案.md](xcp_master_观测标定分视图_设计方案.md)（已批准）。

## 1. 改动内容

### 1.1 `tools/xcp_master/symbol_policy.hpp`
- 新增 `enum class SymbolDisplayCategory { Observation, Calibratable };`
- 新增纯函数 `SymbolDisplayCategory ClassifySymbolForDisplay(const a2l::SymbolInfo&)`：
  - 非 CHARACTERISTIC → Observation；
  - `SymbolStaticWriteUnsupportedReason` 非空 → Observation（只读、非 VALUE、写页不允许等）；
  - 其余 → Calibratable（静态写入资格成立的可标定变量）。

### 1.2 `tools/xcp_master/tui_model.hpp`
- 新增 `enum class CatalogFocusTarget { Search, List };` 与 `NextCatalogFocusTarget(current, reverse)`（两控件环，Tab/Shift+Tab 均在搜索框与列表间切换，不跨入命令框）。
- 新增 `TuiInputModeState::AllowsVariableListAction(selected_view, list_focused)`：
  `!InCommandMode() && selected_view ∈ {0,1,2} && list_focused`。原 `AllowsPreviewListAction` 保留，继续服务观测视图。

### 1.3 `tools/xcp_master/main.cpp`
- **五视图**：`view_labels_ = {"观测变量","可标定目录","标定名单","命令结果","日志"}`（index 0 观测 / 1 目录 / 2 名单 / 3 结果 / 4 日志）。
- **观测视图（0）**：`RebuildPreviewLabels()` 跳过分类为 Calibratable 的符号；清点 `observation_symbol_count_`；
  状态栏 `候选` 改为 `观测 N · 可标定 M`。范围页签（全部变量/仅采样）只作用于观测视图。
- **可标定目录（1）**：
  - 新增独立 `WindowedMenu`（`catalog_labels_`/`catalog_selected_`）与行模型 `RebuildCatalogLabels()`：
    仅列 `ClassifySymbolForDisplay == Calibratable` 的符号，行格式 `name | 值[单位] | 已登记(若已登记) | 类型短标签`，无范围页签，搜素框与观测视图共享。
    含 `catalog_symbols_index_`（name→preview_symbols_ 下标）与 `catalog_row_by_name_`（name→目录行号）。
  - 空目录占位行「（没有可写的标定量；只读特性在观测变量视图）」。
  - `Enter/F4` → `ActivateCatalogRow()` 打开标定表单并自动登记（`OpenCalibrationFor` 已含 `MarkCalibrationOnOpen`）；
    `F3` → `OpenCatalogDetails()`；`F6` 拒绝并提示；`PgUp/PgDn` 按页移动选中行；Tab 两控件焦点环。
- **标定名单（2）**：原「标定」视图整体平移（焦点、键位、PgUp/PgDn、`RebuildCalibrationView()`、`RecordObservationValue` 触发条件均改为视图 2）。
- **命令结果/日志（3/4）**：`RenderPanel` 面板号与 `viewport_` 视图号映射平移（`view_selected_ - 2`）。
- **统计/刷新联动**：
  - `ApplyPreviewSearchResult` 重建两套行模型；
  - `OnPreviewScopeChanged` 同时 `RebuildCatalogLabels()`；
  - `UpdatePreviewLabel` 按 `catalog_row_by_name_` 增量刷新目录行；
  - `MarkCalibrationOnOpen` 准入改为 `ClassifySymbolForDisplay == Calibratable`（覆盖固定轴 CURVE），登记后若在目录视图则重建目录标签。
- **焦点**：`TakeFocusForView` 改为五分支（0 观测列表 / 1 目录列表 / 2 名单 / 3、4 结果日志）。
- 顶部快捷键提示：视图 2（名单）沿用原文案，视图 1（目录）新增提示行。

### 1.4 测试
- `tests/xcp_master_symbol_policy_test.cpp`：新增 `ClassifyObservationAndCalibratableSymbols`、`ClassifiesUnsafeCharacteristicAsObservation`。
- `tests/xcp_master_tui_model_test.cpp`：新增 `CatalogTabCyclesSearchAndList`、`VariableListActionCoversThreeVariableViews`。
- `tests/xcp_master_calibration_view_test.cpp`：`F2CyclesFourViews` → `F2CyclesFiveViews`（0→1→2→3→4→0）。

## 2. 编译与测试结果（Release）

命令：`cmake --build cmake-build-release --target <目标> -j 4`

| 目标 / 用例 | 结果 |
|---|---|
| `xcp_master` 可执行 | 链接成功（无编译错误/告警） |
| `XcpMasterSymbolPolicyTest`（含新增分类用例） | 259 / 259 通过 |
| `XcpMasterPreviewRefreshTest` | 15 / 15 通过 |
| `XcpMasterRenderBenchTest` | 5 / 5 通过（198422 符号：加载 1644 ms / 检索 36.6 ms / 过滤 2.2 ms） |
| 集成用例（`xcp_master_integration_test.cpp` 等） | 编译进 libxcp 主测试目标（非独立 xcp_master 目标），未单独运行 |

行尾核对：`tools/xcp_master/main.cpp` 保持纯 CRLF（5417 行全 `\r`）；其余改动文件保持 LF。`git diff --stat`：6 文件 +411 / -33，无整文件行尾转换。

## 3. 遗留与说明

- 目录行增量刷新依赖行模型在 `RebuildCatalogLabels()` 中重建的 `catalog_row_by_name_` 索引，采样到达时不重建整表。
- 可标定目录 `Enter` 打开标定表单会自动登记；`MarkCalibrationOnOpen`、`RemoveCalibrationViewRow`、`CalibrationUnmark`、`CalibrationMark`、工程配置预置（`RebuildCalibrationView`/`calibrate_added`）均同步重建目录标签，故「已登记」标记即时联动。
- 人工终端验收（设计 §9 的 7 步）未在本环境执行（需真实 TUI 终端与 A2L/ECU）。
