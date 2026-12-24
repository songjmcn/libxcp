# xcp_master 目录页职责分离与观测启停快捷键 · 设计方案

> 状态：**已批准**（用户于 m02417 批准全部七节；五项形态决策见 §1，澄清问答 m02382/m02385/m02388/m02391/m02394/m02397）。
> 本文档为设计基线，**不含任何代码修改**。实施须另行启动，实施后按仓库规范在 code-plan 出实施记录。
> 前置：六视图与目录 Enter 死锁修复已落地（`code-plan/xcp_master_观测名单视图与目录Enter死锁_实施记录.md`）。

## 0. 需求原文（m02337， paraphrase）

1. 观测目录页增加选中观测变量的快捷键（可复用现有键）。
2. 观测目录页不再显示变量观测值，只做可观测变量 overview 与选择。
3. 可标定目录只提供显示与选择，不再提供标定功能；标定功能只放在标定名单。
4. 增加开始观测 / 关闭观测快捷键。

## 1. 已确认决策（澄清问答锁定）

| # | 决策 | 依据 |
|---|---|---|
| D1 | 观测目录：**F6=选中/取消选中**；**Enter=查看详细信息**（不再选中/展开/单读）；行信息精简，详情走 Enter | m02382 用户自定义答复 |
| D2 | 观测目录 **F4 移除**（标定统一归标定名单） | m02385 |
| D3 | 可标定目录：**F6=登记/取消登记**（calmark/calunmark 语义，不开表单）；**Enter=详情**；表单只在标定名单 | m02388 |
| D4 | **两个目录都去掉值列**，静态 overview；实时值只在观测名单、标定名单 | m02391 初选"都保留"与需求2矛盾 → m02394 澄清定为"都去值列" |
| D5 | **F8=观测启停切换**（全局）；F5=停止保留 | m02397 |

## 2. 现状证据（实施前已核实，file:line 为当前工作区）

- 键位分派：main.cpp:1178–1431（顶层 CatchEvent）。F2 切视图 :1453；F5=stop :1220（弹窗内特殊处理 :1187）；F7 命令模式 :1234；F9/F10 连接生命周期 :1225/:1230；弹窗打开时吞 F2/F3/F4/F6/F7/F9/F10 :1182–1186。**F8/F11/F12 空闲**。
- 观测目录（视图0）：Enter→`ActivatePreviewRow`（main.cpp:2435，展开/单读，经 `ActionForPreviewRow` tui_model.hpp:375）；F6→`TogglePreviewWatch`（:2634，Add/Remove）；F4→`OpenCalibration`（:2480→`OpenCalibrationFor` :2494，开表单+`MarkCalibrationOnOpen` 自动登记）；F3→`OpenPreviewDetails`（:2582）。
- 观测目录行文案：`FormatPreviewLabel`（main.cpp:1637）= `名称 | 值/状态 | 采/标定标记 | 类型`；子行（展开值/单读动作/占位）由 `FormatPreviewRowLabel`（:1710）与 `BuildPreviewRows`（tui_model.hpp:342）生成；**`expanded=false` 时只产父行**（tui_model.hpp:347）。
- 可标定目录（视图2）：Enter/F4→`ActivateCatalogRow`（:2106，锁内复制标签→放锁→`CatalogRowSymbolName` 反查→`OpenCalibrationFor`）；F6 拒绝并提示 :1298–1301；F3→`OpenCatalogDetails`（:2126）。行文案 `FormatCatalogLabel`（:2084）= `名称 | 值 | 已登记 | 类型`，**也含实时值列**。
- 登记/取消登记现成路径：`CalibrationMark`（main.cpp:3599，准入复用 `SymbolWriteUnsupportedReason`，与 calmark 命令口径一致，登记后 `RebuildCatalogLabels`）；`CalibrationUnmark`（:3634）。两者均幂等、自带 Say 反馈、**只登记不写 ECU**。
- 观测启停现成路径：`watch` 命令→`StartWatch`（:4434，未连接拒绝 `RequireConnection`、空名单拒绝 :4449、轮询/DAQ 按 `options_.mode` 分流 :4436）；`stop`→`StopWatch`（:4789）。运行态两个原子量：`watching_`（轮询，:4453 store true）、`daq_running_`（:4881，DAQ :4690/:4693）。
- 增量刷新：`UpdatePreviewLabel`（:2383）当前同时刷 预览行/观测名单行/目录行（:2400 `FormatCatalogLabel`）；`RecordObservationValue`（:2342）每样本调 `RequestPreviewRefresh(name)`。
- 展开状态：`expanded_preview_names_` 由观测目录与观测名单共享（`TogglePreviewExpansion` :2419 同时重建两视图）。
- 状态栏/帮助文案：`preview_status_`（:2021–2026，含"Enter 展开/读取，F4 标定"）、`catalog_status_`（:2074–2078，含"Enter/F4 打开标定表单并自动登记"）、`PrintHelp`（:3340–3349）、紧凑帮助 :1042。

## 3. 键位变化总表

| 视图 | 键 | 现状 | 新行为 |
|---|---|---|---|
| 0 观测目录 | Enter | 展开/单次读取 | **详情弹窗**（与 F3 同，`OpenPreviewDetails`） |
| 0 | F4 | 开标定表单 | **吞掉+一行提示**：标定请在可标定目录 F6 登记后到标定名单操作 |
| 0 | F6 | 观测切换 | 不变（`TogglePreviewWatch`） |
| 0 | F3 | 详情 | 不变 |
| 2 可标定目录 | Enter | 开表单+自动登记 | **详情弹窗**（与 F3 同，`OpenCatalogDetails`） |
| 2 | F4 | 开表单+自动登记 | **吞掉+提示**（同视图0） |
| 2 | F6 | 拒绝 | **登记/取消登记切换**（新函数 `ToggleCatalogRegistration`，复用 `CalibrationMark`/`CalibrationUnmark`） |
| 2 | F3 | 详情 | 不变 |
| 1 观测名单 | 全部 | — | **不变**（Enter 展开/单读、F3、F6/Del/Backspace 移出） |
| 3 标定名单 | 全部 | — | **不变**（Enter/F4 表单、Del 移出、F6 观测切换、F3 详情） |
| 全局 | F8 | 空闲 | **启停切换**：`running = watching_ ‖ daq_running_` → `SubmitCommand("stop")` 否则 `SubmitCommand("watch")`；弹窗打开时吞掉（加入 :1182 吞键列表） |
| 全局 | F5 | stop | 不变（含弹窗内特殊路径） |

实现落点：
- 视图0 的 `WindowedMenu` on_enter 回调由 `ActivatePreviewRow` 改为 `OpenPreviewDetails`（组件构造 main.cpp:683 区域）；视图2 的 on_enter 由 `ActivateCatalogRow` 改为 `OpenCatalogDetails`（:702）。顶层 Return 分派同步。
- `ActivatePreviewRow`/`SubmitPreviewReadOnce`/`TogglePreviewExpansion`/`OpenCalibration`（视图0 入口）删除或降级为名单专用；`ActivateCatalogRow` 删除（表单入口只留标定名单的 `ActivateCalibrationViewRow`）。
- F4 在视图0/2：`Say` 一行引导后 `return true`，不弹窗、不登记、不写 ECU。
- F8 分派放在 F5 之后、F9 之前（全局区），弹窗分支吞键列表加 F8。

## 4. 行模型与渲染

- **观测目录**：只建父行——`RebuildPreviewLabels`（:1901）构造 `PreviewRowSource` 时恒 `expanded=false`（`BuildPreviewRows` 即纯父行），不再采集 sample/read_reason 用于行文案。新格式：`名称 | 采(若选中) | 类型短标签`。
- **可标定目录**：新格式 `名称 | 已登记(若登记) | 类型短标签`；`RebuildCatalogLabels`（:2041）不再查 `observation_model_`。
- 两个新格式化做成**纯函数**放 tools/xcp_master/symbol_policy.hpp：
  - `FormatObservationOverviewLabel(const SymbolInfo&, bool watched, bool compact)`；
  - `FormatCalibrationOverviewLabel(const SymbolInfo&, bool registered, bool compact)`。
  类型短标签复用现有纯函数 `FormatSymbolTypeLabel`；名称取 `QualifiedName` 口径（与现有一致，模块前缀策略不变）。
- 名单视图继续用 `FormatPreviewRowLabel`/`FormatPreviewLabel`，**不动**。
- `expanded_preview_names_` 此后只服务观测名单：`ToggleWatchedExpansion`（:2300）不再连带重建目录；视图0 展开路径删除。
- 占位行文案更新：观测目录空结果沿用"（当前范围没有可显示的变量）"；可标定目录沿用现有占位（:2068）。

## 5. 数据流与刷新简化

- `UpdatePreviewLabel`（:2383）**只刷观测名单行**（`watched_labels_`/`watched_row_index_` 增量管线保留）；删除对 `preview_labels_`/`catalog_labels_` 的样本刷新分支。
- 目录重建触发点收敛为：搜索应用（`ApplyPreviewSearchResult` :3050）、观测集合变化（Add/Remove/F6）、登记变化（`CalibrationMark`/`Unmark` 已自带 `RebuildCatalogLabels`）、A2L 重载、F2 进入视图。
- `RecordObservationValue`（:2342）保留 `RequestPreviewRefresh(name)`（名单仍需要），但刷新闭包内目录分支移除；`view_selected_==3` 重建标定名单保留。
- 性能收益：198k 候选规模下两个目录不再随每个采样重排文案；采样热路径只剩名单增量刷新。
- 锁序不变：output→watched、output→calibrate；`ToggleCatalogRegistration` 沿用"锁内复制标签→放锁→`CatalogRowSymbolName` 反查→锁外动作"模式（死锁修复范本），登记状态查询在 `calibrate_mutex_` 下单独完成，Mark/Unmark 自身取锁，无嵌套持锁跨越。

## 6. 错误处理

- F8 复用 `StartWatch`/`StopWatch` 现有守卫：未连接拒绝（"请先 connect（F9）"）、空名单拒绝（"请在变量列表选择变量后按 F6"）、重复启动/停止提示；不新增守卫。
- F6 登记切换：占位行（`CatalogRowSymbolName` 返回 nullopt）不动作；写入资格拒绝由 `CalibrationMark`  Say 原因（与 calmark 口径一致）；已登记/不在名单的幂等提示沿用现有文案。
- F4 提示只说不做；DAQ 运行期 F6 观测切换的拒绝沿用 `Remove`/`Add` 内部守卫，不放宽。
- 弹窗打开时 F8 吞掉，避免表单编辑中误触启停。

## 7. 测试方案（已随设计批准）

新增纯函数单元测试（tests/，LF）：
1. `ObservationToggleAction(bool polling_running, bool daq_running)`（新纯函数，放 tui_model.hpp，返回 Start/Stop 枚举）：四组合全覆盖（停→Start；轮询运行→Stop；DAQ 运行→Stop；双运行→Stop）。
2. `FormatObservationOverviewLabel`：选中含"采"标记、未选不含；**断言不含值列**（无样本值/单位/旧值字样）；类型尾置；compact 模式。
3. `FormatCalibrationOverviewLabel`：已登记含"已登记"、未登记不含；断言不含值列；类型尾置；compact。

既有测试回归（不应破坏）：六视图 F2 循环（`F2CyclesSixViews`）、四视图快捷键放行（`VariableListActionCoversFourVariableViews`，放行范围 0–3 不变）、两焦点 Tab（`PreviewTabCyclesWithinSearchAndList`）、`CatalogRowSymbolNameParsesFirstColumn`。

人工验收清单（目标终端）：
- 未连接时两目录 Enter/F6/F4 不卡死；Enter 出详情弹窗。
- 观测目录 F6 加入后观测名单可见；可标定目录 F6 登记后标定名单可见，再按取消。
- F8 在 polling 与 daq 两种 mode 下启动/停止；F5 仍可强制停止；弹窗中 F8 无动作。
- 实时值只出现在观测名单与标定名单；目录行不随采样变化。
- 视图0/2 按 F4 出引导提示，不弹表单。

## 8. 范围边界

- 不改 libxcp 库本体（include/libxcp、src 不动）。
- 不改观测名单/标定名单的既有行为与键位。
- 不新增命令：复用 watch/stop/calmark/calunmark；`read` 命令仍可在命令模式单读。
- 视图2 不加 Del/Backspace（F6 切换已覆盖取消登记）；不加未请求的新键。
- 文案同步：`preview_status_`、`catalog_status_`、`PrintHelp`、紧凑帮助、README 键盘章节。

## 9. 自审

- 占位符：无 TBD；所有落点带 file:line。
- 矛盾检查：D4 与需求2 的初选矛盾已经 m02394 澄清消除（两目录都去值列）；D2/D3 与"标定只在标定名单"一致（视图0 F4 一并移除）。
- 范围边界：名单视图零改动、库零改动、无新命令；新增接口仅 3 个纯函数（各有测试）。
- 歧义检查：F8"运行态"明确定义为 `watching_ ‖ daq_running_`；F6 登记切换的幂等与拒绝路径均复用现成函数，无第二套规则。
- 风险：目录去值列后用户若想看标定量当前值，需 F6 观测切换（视图3）或 read 命令——已在帮助文案引导；无其他已知风险。