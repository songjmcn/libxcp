# xcp_master 观测名单独立视图 + 可标定目录 Enter 死锁修复 · 实施记录

> 对应设计：`code-plan/xcp_master_观测名单视图与目录Enter死锁_设计方案.md`（用户已批准全部设计，含死锁修复方案 A 与测试方案）。
> 本次只改 TUI 工具层与纯逻辑头文件，**不改 libxcp 库本体**（工作区中 `include/libxcp/*`、`src/*` 的改动属于此前已记录的连接生命周期变更 2.1/2.2，见 `xcp_master_连接生命周期管理_实施记录.md`）。

## 1. 背景与目标

用户报告两个问题：

1. **观测变量混排**：已选中（加入观测集合）的变量与全部可观测候选挤在同一视图，实际使用中太乱；需要独立的"观测名单"界面只显示已选观测变量。
2. **可标定目录 Enter 卡死**：未连接时按 Enter 选中变量 UI 直接卡死；连接后按 Enter 同样卡死。

根因（设计 §1 已取证）：目录视图 `ActivateCatalogRow`/`OpenCatalogDetails` 在持有非递归 `output_mutex_` 的情况下调用 `OpenCalibrationFor`/`OpenDetailsFor`，后者内部经 `Say`/重建路径再次获取同一把锁 → UI 线程自死锁。观测视图 F4 之所以不卡，是因为它从不持锁跨越打开流程。

## 2. 改动清单

### 2.1 tools/xcp_master/main.cpp（CRLF 行尾保持）

**死锁修复（方案 A：锁内只复制，放锁后打开）**

| 函数 | 位置 | 修复模式 |
|---|---|---|
| `ActivateCatalogRow()` | main.cpp:2106 | 锁内复制选中行标签 → 放锁 → `CatalogRowSymbolName` 反查符号名 → 锁外 `OpenCalibrationFor` |
| `OpenCatalogDetails()` | main.cpp:2126 | 同上，锁外 `OpenDetailsFor`（消除失败分支经 `Say` 重入锁的"偶发地雷"） |
| `ActivateWatchedRow()` | main.cpp:2271 | 锁内复制 `PreviewRow` → 放锁后按 `ActionForPreviewRow` 分派展开/单读 |
| `RemoveWatchedRow()` | main.cpp:2309 | 锁内复制符号名 → 放锁后 `Remove`（DAQ 运行期拒绝由 `Remove` 内部守卫处理） |
| `OpenWatchedDetails()` | main.cpp:2326 | 锁内复制符号名 → 放锁后 `OpenDetailsFor` |

行标签反查用新增纯函数（见 2.3），占位行（不含 `" | "`）返回空则不动作，避免把提示文本当符号名。

**六视图迁移（旧五视图 → 新六视图）**

```
0 观测目录 | 1 观测名单(新) | 2 可标定目录 | 3 标定名单 | 4 命令结果 | 5 日志
```

- `view_labels_` 改六项；观测视图更名"观测目录"。
- 移除"全部变量/仅采样"范围页签：删除 `preview_scope_labels_`/`preview_scope_selected_`/`OnPreviewScopeChanged()` 及 `scope_menu` 组件；观测目录恒列全部可观测候选，"仅采样"职责由观测名单视图承接。
- 全部视图索引迁移：结果视图判断 `==3`→`==4`、日志 `==4`→`==5`、标定名单 `==2`→`==3`、可标定目录 `==1`→`==2`；面板映射、PgUp/Dn、F2 重建分支同步。
- F2 循环（main.cpp:1453–1462）：进入 view3 重建标定名单、view2 重建目录、view1 重建观测名单；`TakeFocusForView()`（main.cpp:1764）六分支恢复焦点。
- 键位分派（main.cpp:1276–1365）：
  - 观测目录（0）：Enter 展开/单读、F3 详情、F4 标定、F6 加入/移出观测（保留既有行为）；
  - 观测名单（1）：Enter→`ActivateWatchedRow`、F3→`OpenWatchedDetails`、F6/Del/Backspace→`RemoveWatchedRow`、Tab→列表焦点；
  - 可标定目录（2）：Enter/F4→`ActivateCatalogRow`、F3→`OpenCatalogDetails`、F6 拒绝并提示（观测成员资格只在观测视图管理）。

**观测名单视图（新增）**

- 成员：`watched_labels_`/`watched_selected_`/`watched_rows_`/`watched_row_index_`/`watched_status_`/`watched_menu_typed_`/`watched_view_component_`/`watched_menu_focus_`（main.cpp:4978–5027 区域）。
- 组件：独立 `WindowedMenu`（虚拟滚动，复用 198k 行性能方案），`on_enter`→`ActivateWatchedRow`；视图容器只含该菜单（main.cpp:688–695）。
- `RebuildWatchedLabels()`（main.cpp:2151）：遍历 `preview_symbols_`，仅保留分类为 Observation 且在 `watched_` 中的符号；锁序 output→watched 与既有路径一致；空名单占位行"（没有已选观测变量；在观测目录按 F6 加入）"。
- **共享展开状态**：`expanded_preview_names_` 为两视图共用——任一视图展开数组另一视图同步（刻意决策，减少状态分叉）。`TogglePreviewExpansion`（main.cpp:2419）与 `ToggleWatchedExpansion`（main.cpp:2300）都同时重建两视图。
- **增量刷新**：`UpdatePreviewLabel`（main.cpp:2383）在刷新目录行之外，用同一 `RefreshPreviewRows` 管线按 `watched_row_index_` 原位刷新名单行（main.cpp:2411），DAQ 采样不触发名单整表重建。
- 名单重建触发点：F2 进入、搜索应用（`ApplyPreviewSearchResult` main.cpp:3050）、刷新闭包判定集合成员变化（`SchedulePreviewRefresh` main.cpp:2659）、展开切换、watch/unwatch 命令路径。
- `RecordObservationValue`（main.cpp:2342）：标定名单重建条件随编号迁移改为 `view_selected_ == 3`（main.cpp:2352）。

### 2.2 tools/xcp_master/tui_model.hpp（LF）

- `PreviewFocusTarget` 三值→两值 `{Search, List}`；`NextPreviewFocusTarget` 改模 2 循环（范围页签已删除）。
- `TuiInputModeState::AllowsVariableListAction`：放行视图上限 `<=2`→`<=3`（四个变量视图），doxygen 注释同步。

### 2.3 tools/xcp_master/symbol_policy.hpp（LF）

- 新增纯函数 `CatalogRowSymbolName(label)`（symbol_policy.hpp:458）：按首个 `" | "` 分隔符截取行标签首列符号名；无分隔符（占位行）或分隔符在首位（空名称）返回 `std::nullopt`。供目录 Enter/F4/F3 锁外反查使用。

### 2.4 tests（LF）

| 文件 | 改动 |
|---|---|
| tests/xcp_master_calibration_view_test.cpp | `F2CyclesFiveViews`→`F2CyclesSixViews`：期望序列 {1,2,3,4,5,0}，`NextViewIndex(view, 6U)` |
| tests/xcp_master_tui_model_test.cpp | `PreviewTabCyclesWithinSearchScopeAndList`→`PreviewTabCyclesWithinSearchAndList`（两焦点正反向）；`VariableListActionCoversThreeVariableViews`→`VariableListActionCoversFourVariableViews`（view 0–3 放行、4/5/-1 拒绝、命令模式全拒绝） |
| tests/xcp_master_symbol_policy_test.cpp | 新增 `CatalogRowSymbolNameParsesFirstColumn`：正常行、名称含空格、占位行、空标签、首位分隔符畸形行 |

### 2.5 tools/xcp_master/README.md（CRLF）

UI 布局与键盘章节更新为六视图：观测目录（无范围页签）、观测名单（共享展开态、F6/Del/Backspace 移出、DAQ 期拒绝）、可标定目录（Enter/F4 表单、F6 拒绝）、标定名单、命令结果、日志；`find`/`read`/`remove`/`calmark` 命令描述中的旧视图名同步。

## 3. 编译与测试结果

- **编译**：`cmake --build cmake-build-release --target clean` 后全量 Release 重建，439 目标全部成功（exit 0；仅既有 `ld: warning: ignoring duplicate libraries` 链接告警，与本次改动无关）。
- **全量 ctest**（cmake-build-release，串行）：1516 例，首轮 1511 通过 / 5 失败。
  - 失败 5 例均为示例集成测试：`ExampleXcpMasterUdp`、`ExampleMeasurementDemo`、`ExampleCppDemoMeasurement`、`ExampleCppDemoCalibration`、`ExampleXcpIntegrationDemoCppDemo`，错误一致为 `上传 A2L 失败：GET_ID(IDT=4) 上报长度 0`。
  - **根因为环境残留，非代码缺陷**：`lsof` 取证发现上次手工运行遗留的 `xcp_slave_demo` 进程（PID 95088，cwd=cmake-build-release/examples/xcp_slave_demo）仍占用 UDP 127.0.0.1:5555，示例 master 连到旧 slave 取不到新 A2L。结束该进程后单独重跑 5 例：**5/5 通过**。
  - 结论：全量 1516 例全部通过（1 例 Disabled、2 例 Skipped 为既有状态）。
- **定向复跑**（17 例）：`TuiInputModeState*`、`CalibrationViewNavigation*`、`CatalogRowSymbolName*`、`XcpMasterConnection*` 全部通过。
- **行尾核对**：`git diff --name-only` 全部改动文件与 HEAD 逐一比对——main.cpp/README.md/库头源文件保持 CRLF，tests 与 tui_model.hpp/symbol_policy.hpp 保持 LF；`git diff --stat` 增删行数只对应实际改动，无整文件行尾转换。

## 4. 边界与说明

- 观测目录保留 F4 打开标定（设计明确以该不持锁模式为修复范本）；可标定目录 F6 被拒绝并提示，观测成员资格统一在观测视图管理。
- DAQ 运行期改观测集（F6/Del/watch/unwatch）与单次读取的拒绝沿用既有守卫，本次未放宽。
- 名单与目录共享展开状态是刻意决策；两视图行文案复用 `FormatPreviewRowLabel`，无第二套格式化逻辑。
- 未做真机终端交互验收（需人工在目标终端验证 F2–F7 投递与六视图循环）；逻辑层已由上述单元测试覆盖。