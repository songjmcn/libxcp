# xcp_master 观测名单独立视图 + 可标定目录 Enter 死锁修复 · 设计方案

> 日期：2026-12-24；状态：**待批准**（批准前不改任何代码）。
> 用户已确认三项决策（m01976 / m01979 / m01982）：
> 1. 新增独立"观测名单"视图，插在观测目录之后（共 6 视图）；
> 2. 移除观测目录的"全部变量/仅采样"范围页签；
> 3. 观测名单采用与标定名单对称的完整键位（无搜索框）。
> 本文所有行号均指 `tools/xcp_master/main.cpp`（除特别注明）。

## 1. 背景与根因分析

### 1.1 问题 A：可标定目录按 Enter/F4 界面卡死（已定位：UI 线程自死锁）

死锁证据链：

```
CatchEvent（UI 线程）
  └─ ActivateCatalogRow()          :1265（F4 分支）/ :695（WindowedMenu on_enter，即 Enter）
       ├─ lock(output_mutex_)      :2031  ← 第一次加锁（保护读 catalog_labels_）
       └─ OpenCalibrationFor(name) :2041
            └─ lock(output_mutex_) :2217  ← 同一线程第二次加同一把非递归锁 → 永久阻塞
```

- `output_mutex_` 为非递归 `mutable std::mutex`（:4585）。同线程重入即死锁，UI 线程停摆 → 整个 TUI 无响应。
- 即使绕过 :2217，后续链路仍撞锁：`MarkCalibrationOnOpen`（:2235）→ `Say()`（:2260 → :4531 加锁）、`RebuildCalibrationView()`（:2261 → :1724 加锁）、`RebuildCatalogLabels()`（:2262 → :1971 加锁）。
- **与连接状态无关**：纯互斥量死锁、不涉及 I/O，故未连接与连接后均卡死（与用户现象吻合）。
- 观测视图 F4 不卡的原因：`OpenCalibration()`（:2193）**不持锁**调 `OpenCalibrationFor` —— 既有正确模式；目录视图接入时外层多加了一把锁导致重入。
- **同类隐患**：目录 F3 → `OpenCatalogDetails()`（:2046）持锁调 `OpenDetailsFor`（:2269），后者失败分支（终端过小 :2271 / 符号不存在 :2277 / 弹窗失败 :2286）调 `Say()` → 同样死锁；成功路径恰好不加锁，属"偶发地雷"。
- **附带竞态**：`RebuildCatalogLabels()` 在锁外执行 `catalog_labels_.clear()` / `catalog_symbols_index_.clear()`（:1969–1970），随后才加锁（:1971）；worker 线程 `calmark` 命令路径（`CalibrationMark` :3337）会调它，与 UI 线程读存在竞态窗口。本次一并修复。

### 1.2 问题 B：已选中观测变量没有独立界面

- 现 5 视图（:4704）：观测变量 / 可标定目录 / 标定名单 / 命令结果 / 日志。
- 观测视图把"全部可观测变量"与"已选中（`watched_`）变量"混在同一列表：选中行仅追加"采"字标记（:1594），靠"全部/仅采样"页签过滤（:1860，`preview_scope_selected_==1` 时只保留 watched）。大库下选中项淹没在候选中。
- 标定侧已分离（可标定目录 vs 标定名单），观测侧不对称。
- 数据基础已就绪，**无需新增数据模型**：`watched_`（观测集合，`watched_mutex_` 保护）、`observation_model_`（最近样本）、`Add/Remove`（:3223/:3277，DAQ 运行期禁止改集合）、F6 切换（`TogglePreviewWatch` :2347）、增量刷新管线（`RequestPreviewRefresh`/`SchedulePreviewRefresh` :2360–2400、`UpdatePreviewLabel` :2098）。

## 2. 方案总览

| 项 | 决策 |
|---|---|
| 问题 A 修复 | **方案 A（推荐，待批准）**：收缩 `ActivateCatalogRow`/`OpenCatalogDetails` 锁范围至"锁内复制行标签"，放锁后再调 `OpenCalibrationFor`/`OpenDetailsFor`；`RebuildCatalogLabels` 的 clear 移入锁内。不改锁类型、不改库层。否决方案 B（`recursive_mutex`）：掩盖锁序问题（既有约定 `output_mutex_ → calibrate_mutex_`，:1683 注释），审计更难。 |
| 问题 B 形态 | 新增独立"观测名单"视图（视图 1），与"可标定目录/标定名单"对称（已确认 m01976）。 |
| 范围页签 | 移除"全部/仅采样"页签及 `scope_menu`（已确认 m01979）。 |
| 观测名单键位 | 与标定名单对称的完整键位，无搜索框（已确认 m01982）。 |
| 视图 0 命名 | "观测变量" → "观测目录"（与"可标定目录"对仗；纯文案，随本方案一并批准）。 |

## 3. 视图布局与编号迁移

新布局（6 视图）：

```
0 观测目录 | 1 观测名单(新) | 2 可标定目录 | 3 标定名单 | 4 命令结果 | 5 日志
```

编号迁移（旧 → 新）：可标定目录 1→2；标定名单 2→3；命令结果 3→4；日志 4→5。观测目录保持 0。

**硬编码视图号落点清单**（grep 核实，实施时逐一迁移并复查）：

| 位置 | 现状 | 迁移 |
|---|---|---|
| :995 / :1001 | 帮助文案 view==2（名单）/ view==1（目录） | →3 / →2；新增 view==1（观测名单）帮助行 |
| :1118–1120 | 主面板选择 view==0 preview / view==1 catalog | 插入 view==1 watched_panel；catalog →2 |
| :1209 | 标定名单键位 view==2 | →3 |
| :1240 / :1297 | 观测视图键位/Tab view==0 | 不变 |
| :1258 / :1274 | 目录键位/Tab view==1 | →2 |
| :1325–1361 | PgUp/PgDn 分支与结果/日志判断（view==3、`view_selected_ - 2U`） | 名单分支 →3；目录分支 →2；新增名单分支 1；结果判断 →4；面板映射 `- 2U` → `- 3U` |
| :1387–1388 | F2 进入时重建：view==2 名单 / view==1 目录 | →3 / →2；新增 view==1 时 `RebuildWatchedLabels()` |
| :2067 | `RecordObservationValue` view==2 重建名单 | →3；新增 view==1 刷新观测名单行 |
| `TakeFocusForView` :1693 | 5 分支 | 6 分支（新增 case 1 = watched_menu 焦点） |
| `RenderPanel(1U/2U)` :710–711 | 面板号 1=结果 2=日志 | 面板号不变，仅视图映射平移 |
| `view_labels_` :4704 | 5 项 | 6 项（含视图 0 更名） |
| `tui_model.hpp:487` `AllowsVariableListAction` | `selected_view ∈ [0,2]` | → `[0,3]`（四个变量视图） |
| `AllowsPreviewListAction`（tui_model.hpp:476） | view==0 | 不变 |
| `NextViewIndex` | 按 `view_labels_.size()` 取模 | 无需改（自动 6 循环） |

## 4. 组件设计

### 4.1 死锁修复（问题 A，tools 层最小改动）

1. `ActivateCatalogRow()`（:2030）：
   ```
   { lock(output_mutex_); 校验选中行; 复制 label 到局部 std::string; }  // 锁到此释放
   解析 name（占位行无 " | " → 返回）;
   OpenCalibrationFor(name);   // 锁外调用，与观测视图 F4 模式一致
   ```
2. `OpenCatalogDetails()`（:2045）：同样"锁内复制 → 锁外调 `OpenDetailsFor`"。
3. `RebuildCatalogLabels()`（:1968）：两个 `clear()` 移入 `output_mutex_` 锁内（保持既有锁序 `output_mutex_ → watched_mutex_`）。
4. 安全性论证：`OpenCalibrationFor` 内部共享状态自带锁（`calibration_form_`/`observation_model_` 读写在 :2217–2224 锁内）；`database_` 加载后只读；`modal_*` 为 UI 线程独占。观测视图 F4/F3 已按此模式运行无事故。`catalog_labels_` 的并发写来自 worker `calmark` → `RebuildCatalogLabels`（持锁），故"读行必须持锁"保留，只是不再持锁跨越整个打开流程。
5. 可测性 seams（新增纯函数，随本方案批准）：`symbol_policy.hpp` 增 `CatalogRowSymbolName(std::string_view label) → std::optional<std::string>`（按首个 " | " 切分；占位行返回空），`ActivateCatalogRow`/`OpenCatalogDetails` 复用，配单测。

### 4.2 观测名单视图（问题 B，纯显示层）

**新增成员**（全部 UI 线程语义，行模型由 `output_mutex_` 保护，与 catalog 同规格）：
- `watched_labels_`（vector<string>）、`watched_selected_`（int）；
- `watched_rows_`（复用 `PreviewRow` 行模型：父行 + 展开子行 + 单次读取动作行）、`watched_row_index_`（name→行区间）、`watched_row_by_name_`（name→父行号，增量刷新用）；
- `watched_menu_typed_` / `watched_menu_focus_` / `watched_view_component_`（独立 `WindowedMenu`，on_enter → `ActivateWatchedRow()`）。

**行模型构建** `RebuildWatchedLabels()`：遍历 `preview_symbols_`，仅保留 `ClassifySymbolForDisplay == Observation` 且在 `watched_` 中的符号（锁序 output → watched），按现有 `PreviewRow` 展开规则生成行（**共享 `expanded_preview_names_`**：在任一视图展开数组，另一视图同步展开——刻意决策，减少状态分叉）；行文案复用 `FormatPreviewRowLabel`（含"采"标记、样本值、状态）。空名单占位行："（没有已选观测变量；在观测目录按 F6 加入）"。

**键位**（视图 1，列表聚焦且非命令模式）：
| 键 | 行为 |
|---|---|
| ↑↓ / PgUp / PgDn | 选择 / 翻页（WindowedMenu + ClampCalibrationSelection，同目录模式） |
| Enter | `ActivateWatchedRow()`：数组父行展开/折叠；标量/读取动作行发起单次读取（复用 `ActionForPreviewRow` + `SubmitPreviewReadOnce` 语义，DAQ 期拒绝单次读取为既有规则） |
| F3 | 只读详情（`OpenDetailsFor`，锁外调用模式） |
| F6 / Del | 移出观测（`Remove(name)`；DAQ 运行期拒绝，沿用 :3278 守卫与提示） |
| Tab | 视图内仅列表一个可聚焦控件，Tab 保持列表焦点（不跨入命令框，与目录两控件环不同） |
| F2 | 循环视图（既有） |

**状态行与帮助**：仿 `catalog_status_` 增 `watched_status_`（"观测名单 N 项 · 采样中/已停止"）与窗口文本；顶部帮助行新增视图 1 文案（compact/完整两档，仿 :995–1007）。

**不引入**：搜索框、新数据模型、新线程、新锁。

### 4.3 移除范围页签

- 删除 `scope_menu`/`scope_options`（:674–677）、`preview_scope_labels_`（:4707）、`preview_scope_selected_`（:4728）、`OnPreviewScopeChanged()`（:2127，唯一调用方即页签 on_change）。
- `RebuildPreviewLabels()` 删除 :1860 的 scope 过滤（观测目录恒为"全部可观测"）；:1960 的"仅采样/全部"文案改为固定"全部"或并入观测计数。
- `preview_view` 容器（:688）去掉 scope_menu；CatchEvent 捕获列表（:1139 附近）同步去掉 scope_menu。
- 职责承接：原"仅采样"= 新视图 1；原"全部"= 视图 0 恒态。

### 4.4 刷新接线（数据流）

```
DAQ/单次读取样本 → RecordObservationValue(:2058)
  → observation_model_.UpdateValue（output_mutex_ 内）
  → RequestPreviewRefresh(name) → SchedulePreviewRefresh → UI 线程 Post
      → UpdatePreviewLabel(name)：既有 preview/catalog 行增量之外，
        新增 watched_row_by_name_ 命中时同式刷新 watched_labels_
  → view_selected_==1 时按需重建/刷新观测名单（仿 :2067 名单视图触发）

Add/Remove（F6、watch/unwatch 命令）
  → watched_ 变更（watched_mutex_ 内）→ RequestPreviewRefresh(name, true)
  → rebuild 路径：RebuildPreviewLabels() + RebuildWatchedLabels()（新增）
    + RebuildCatalogLabels()（登记态联动，既有）

F2 进入视图 1 → RebuildWatchedLabels()（按需，仿名单视图 :1387）
```

- 锁纪律（吸取问题 A 教训，写入实施约束）：**任何 UI 动作函数不得在持有 `output_mutex_` 时调用 `Say`/`Rebuild*`/`Open*For`**；一律"锁内复制快照 → 放锁 → 动作"。新增 `RebuildWatchedLabels`/`UpdateWatchedLabel` 自身内部加锁，调用方不持锁。
- 线程模型不变：样本写 observation_model_ 在 worker，行模型重建/增量在 UI 线程 Post 闭包；`watched_labels_` 与 `catalog_labels_` 同规格受 `output_mutex_` 保护。

## 5. 错误处理

| 场景 | 行为（全部沿用既有守卫，不新增错误路径） |
|---|---|
| DAQ 运行期 F6/Del 改观测集 | `Add/Remove` 拒绝："DAQ 运行期间不能修改观测集；请先 stop。"（:3225/:3279） |
| DAQ 运行期 Enter 单次读取 | `SubmitPreviewReadOnce` 拒绝并记失败样本（:2168） |
| 未连接时单次读取/写操作 | `RequireConnection` 友好拒绝（:3472）；观测名单登记本身离线可用 |
| A2L 重载后候选失效 | 行文案"A2L候选已失效（Del 清理）"既有模式；Del 在观测名单语义=移出观测 |
| 空观测名单 | 占位行提示去观测目录 F6 加入 |
| 终端 < 80×24 | `terminal_too_small_` 守卫禁用详情/编辑（既有） |
| 目录 Enter/F3（修复后） | 正常打开表单/详情；失败分支经 `Say` 提示（不再死锁） |

## 6. 测试方案（主动提供，待确认）

1. **单元测试（新增/更新）**：
   - `F2CyclesFiveViews` → `F2CyclesSixViews`（0→1→2→3→4→5→0）；
   - `VariableListActionCoversThreeVariableViews` → 覆盖 [0,3] 四视图；
   - 新增 `CatalogRowSymbolName`：正常行取首个 " | " 前缀、占位行返回空、空串返回空；
   - 新增观测名单行模型纯逻辑（若抽 `BuildWatchedRows` 过滤函数）：只含 watched 且 Observation 类符号、空集合占位。
2. **回归**：全量 `ctest`（当前基线 1515 通过 / 0 失败）保持绿；重点 `XcpMasterSymbolPolicyTest`、`XcpMasterPreviewRefreshTest`、`XcpMasterRenderBenchTest`、`XcpMasterTool*`。
3. **死锁修复验证**：UI 线程死锁无法单测直接覆盖 → 以锁范围代码审查 + **人工 TUI 验收清单**验证：
   - 未连接：目录 Enter/F4 打开表单不卡死、F3 打开详情不卡死、Esc 关闭正常；
   - 连接后：同上 + 表单回读/申请写入流程正常；
   - 观测名单：F6 加入/移出、Enter 展开/单读、F3、PgUp/Dn、F2 六视图循环、DAQ 采样实时刷新、DAQ 期改集合被拒。
4. 编译按仓库规范：先 clean 再 Release 全量重建；行尾保持（main.cpp CRLF、tui_model.hpp/symbol_policy.hpp 按既有格式、新文档 LF）。

## 7. 范围边界

- **库层零改动**（问题 A/B 均为 tools 层）；不改传输/会话/DAQ 语义。
- `watched_` 仍是唯一观测集合；`save`/预载/`watch`/`unwatch` 命令语义不变。
- 不新增线程、不新增锁、不改锁类型；仅新增 1 个纯函数 seam（`CatalogRowSymbolName`）与观测名单显示层成员/函数。
- 视图 0 仅更名文案；结果/日志面板号（1/2）不变。

## 8. 风险与缓解

| 风险 | 缓解 |
|---|---|
| 视图号平移遗漏（约 20 处硬编码） | §3 落点清单逐一核对 + 实施后全量 grep `view_selected_` 复查 + 六视图循环测试 |
| 共享展开状态跨视图联动 | 刻意决策并写入帮助/文档；两视图行模型同源，语义一致 |
| 观测名单重建开销 | 名单规模小（人工选择）；DAQ 高速样本走增量行刷新，不整表重建 |
| 死锁修复引入新竞态 | 保留"读行持锁"，仅收缩锁范围；§4.4 锁纪律作为实施约束 |

## 9. 自审记录

- 无占位符；视图编号、面板号映射、锁序前后一致。
- 三项用户决策（m01976/m01979/m01982）均已落入 §2–§4；死锁证据链经当前代码逐行核实。
- 范围边界明确：库层零改动、无新线程/新锁；新增函数仅 1 个纯函数 seam + 显示层内部函数。
- 测试方案含死锁的人工验收路径（诚实说明单测局限）。
