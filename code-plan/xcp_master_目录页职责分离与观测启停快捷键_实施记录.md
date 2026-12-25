# xcp_master 目录页职责分离与 F8 观测启停 · 实施记录

> 对应设计：`code-plan/xcp_master_目录页职责分离与观测启停快捷键_设计方案.md`（用户已批准，m02429 指示开始实施）。
> 本次只改 TUI 工具层（`tools/xcp_master/`）、对应测试与 README；**不改 libxcp 库本体**。

## 1. 目标

1. 两个目录视图（观测目录、可标定目录）改为**纯概览 + 选择**页：去掉实时值列、去掉展开、去掉单读；Enter/F3 = 只读详情；F6 在观测目录切换观测成员、在可标定目录登记/取消登记。
2. 新增全局 F8 = 观测启停切换（运行中 → `stop`，否则 → `watch`，复用现有守卫）。
3. 样本热路径不再重建两个目录的文案（只刷观测名单）。

## 2. 改动清单

### 2.1 `tools/xcp_master/symbol_policy.hpp`（LF）

- 新增 `detail::OverviewKindName(const a2l::SymbolInfo&) -> std::string_view`：与原 `KindName` 同口径，供本头文件内的目录标签用（不改匿名 namespace 的旧函数）。
- 新增 `FormatObservationOverviewLabel(symbol, watched, compact)` → `名称 | 采/— | 类型短标签`。
- 新增 `FormatCalibrationOverviewLabel(symbol, registered, compact)` → `名称 | 已登记/— | 类型短标签`。
- 两个函数都**不读取样本**、不含值列/单位。

### 2.2 `tools/xcp_master/tui_model.hpp`（LF）

- 新增 `enum class ObservationToggleCommand { Start, Stop }` 与纯函数
  `ObservationToggleAction(bool polling_running, bool daq_running)`：任一运行 → `Stop`，否则 → `Start`。

### 2.3 `tools/xcp_master/main.cpp`（CRLF 保持，106 增 / 167 删）

| 落点 | 改动 |
|---|---|
| `CliApp` 组件构造（:685–702） | 观测目录菜单 `on_enter` → `OpenPreviewDetails`；可标定目录 `on_enter` → `OpenCatalogDetails` |
| 顶层 `CatchEvent`（:1187–1192） | 模态打开时吞掉 F8（与 F2–F7/F9/F10 同列） |
| 顶层 `CatchEvent`（:1227–1237） | 新增 F8 分支：`ObservationToggleAction(watching_.load(), daq_running_.load())` → `SubmitCommand("stop"/"watch")` |
| view 0（:1291–1309） | F6 切换观测成员；F4 改为一行引导提示「标定请在可标定目录按 F6 登记后，到标定名单按 Enter/F4 打开标定表单」；F3 = `OpenPreviewDetails` |
| view 2（:1310–1328） | F6 新增 `ToggleCatalogRegistration()`；F4 改为一行引导提示（标定表单只在标定名单）；F3 = `OpenCatalogDetails` |
| `RebuildPreviewLabels`（:1924） | 只建父行（`PreviewRowSource{name,false,false,false,0U,false,false}`），无样本/展开/读取行；标签 = `FormatObservationOverviewLabel`；状态文案「N 个观测变量… \| Enter 详情，F6 观测，F7 命令」 |
| `RebuildCatalogLabels`（:2040） | 锁序 output→watched→calibrate（新增 calibrate 锁，读登记态）；标签 = `FormatCalibrationOverviewLabel`；状态文案「N 个可标定变量… \| Enter 详情，F6 登记，F7 命令」；删除旧 `FormatCatalogLabel` |
| 删除 | `FormatCatalogLabel`、`ActivateCatalogRow`、`TogglePreviewExpansion`、`ActivatePreviewRow`、`OpenCalibration`（目录页不再可达） |
| 新增 `ToggleCatalogRegistration`（:2107） | 锁内复制标签 → 放锁 → `CatalogRowSymbolName` → `database_.Find` → `QualifiedName` → 读登记态 → `CalibrationMark` / `CalibrationUnmark`（复用现有准入/幂等/DAQ 守卫，不开表单、不写 ECU） |
| `UpdatePreviewLabel`（:2381） | 改为只刷 `watched_labels_`（`RefreshPreviewRows`）；目录行不再随样本刷新 |
| `ToggleWatchedExpansion`（:2298） | 只重建观测名单（观测目录已无展开行） |
| 帮助文案（:1044–1045 等） | 紧凑帮助加 `F8启停`，完整帮助加 `F8 观测启停`；view0 / view2 的键位提示随新职责更新 |
| `PrintHelp`（:3281） | 更新观测目录 / 可标定目录键位说明；新增 F8 说明 |

锁序保持不变（output_mutex_ → watched_mutex_ → calibrate_mutex_）；F8 分支与既有 F5 同层，不会把当前命令草稿提交。

### 2.4 测试（LF）

- `tests/xcp_master_tui_model_test.cpp`：新增 `ObservationToggleActionTest.MapsRunStateToStartOrStop`（四种组合）。
- `tests/xcp_master_symbol_policy_test.cpp`：新增
  `ObservationOverviewLabelMarksSelection`、`CalibrationOverviewLabelMarksRegistration`
  （选中/登记标记、类型尾置、恰好两列分隔符、不含值列、compact 模式）。
- 既有六视图 F2 循环、四视图快捷键放行、Tab 焦点环、`CatalogRowSymbolName` 测试全部通过，未改动。
- 未新增 CMake 目标（新用例直接挂在已有 `XcpMasterSymbolPolicyTest` 里）。

### 2.5 文档

- `tools/xcp_master/README.md`、`README.md`：键盘章节 / 六视图段落改为新职责与新键位，同步 F8 与 F4 引导语义。

## 3. 测试结果

- 构建：`cmake --build cmake-build-release --target xcp_master -j 4` 成功。
- 构建并运行：`XcpMasterSymbolPolicyTest`（273/273）、`XcpMasterPreviewRefreshTest`（15/15）、`XcpMasterRenderBenchTest`（5/5）、`XcpMasterConnectionTest`（14/14）全部通过。
- `ctest -R "XcpMasterSymbolPolicyTest|XcpMasterSymbolDisplayTest|XcpMasterCalibrationPolicyTest|Tui|XcpMasterPreview|XcpMasterRenderBenchTest|XcpMasterConnectionPolicyTest|XcpMasterConnectionControllerTest|XcpMasterTransportCloseQueryTest|XcpMasterTool" -j 4`：102/102 通过。
- 全量 `ctest -j 8 --output-on-failure`：**1519/1519 通过**（3 条 Disabled/Skipped 为既有）。
- 行尾检查：`git diff --numstat` 只对应实际改动，无整文件行尾翻转。

## 4. 未验证项

- 本环境无法开 PTY（`openpty` 报 `out of device`），**没有做真实终端交互冒烟**；人工验收清单（设计 §7：未连接时两目录 Enter/F6/F4 不卡死、F6 加入/登记后对应名单可见并可再次取消、F8 在 polling/daq 两种 mode 下启停、弹窗中 F8 无动作、实时值只在两个名单视图）需在目标终端按清单执行。
- Enter 的两个目标函数（`OpenPreviewDetails` / `OpenCatalogDetails`）此前已作为 F3 使用且均在锁外打开详情，未引入新的锁嵌套路径。
