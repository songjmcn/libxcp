# xcp_master 观测变量 / 可标定变量分视图显示 · 设计方案

> 状态：**已批准**（2026-12-24，用户逐节确认：第 1–4 节全部批准，含第 2 节
> 共享搜索取舍，见 m00139）。本文档与配套 SVG 效果图为设计产物，不含任何
> 程序代码改动；实施须另行启动，批准后按第 5–9 节执行并在 code-plan/ 出实施记录。
> 配套效果图见第 10 节。

## 1. 需求与已确认决策

用户原始需求（m00001）：分析 tools/xcp_master TUI，把通过 A2L 读取的变量按
「观测变量」与「可标定变量」分开显示；出方案并同步出效果图。

澄清问答已确认的决策：

| # | 决策点 | 用户选择 | 出处 |
|---|---|---|---|
| D1 | 视图组织 | **五视图**：观测变量 / 可标定目录 / 标定名单 / 命令结果 / 日志 | m00094 |
| D2 | 可标定目录收录口径 | **仅可写的 CHARACTERISTIC** | m00098 |
| D3 | 只读 CHARACTERISTIC 去向 | **归入观测变量视图**（F6 采样仍仅限 MEASUREMENT） | m00103 |
| D4 | 测试方案 | **需要**，方案中附测试方案（第 9 节） | m00107 |

## 2. 现状与缺口

- 现四视图（`tools/xcp_master/main.cpp:4292`）：变量预览 / 标定 / 命令结果 / 日志。
- 「变量预览」候选 = MEASUREMENT + CHARACTERISTIC 混合
  （`tools/xcp_master/main.cpp:2583-2584` 过滤），范围页签仅「全部变量 / 仅采样」
  （`tools/xcp_master/main.cpp:4294`），行尾靠「采 / 标定」小标记区分类别。
- 「标定」视图只是 **已登记工作清单**（calmark / F4 登记，Del 移出），
  不是可标定变量目录（`tools/xcp_master/main.cpp:1622-1650` RebuildCalibrationView）。
- 缺口：没有按 A2L 类别分开的浏览入口；想找"全部可标定变量"只能回混合列表。

## 3. 视图布局（D1）

顶部页签改为五项，F2 循环顺序即下表顺序：

| 视图号 | 名称 | 内容 | 范围页签 | 搜索框 |
|---|---|---|---|---|
| 0 | 观测变量 | MEASUREMENT + 只读 CHARACTERISTIC（D3） | 全部变量 / 仅采样（语义不变，"全部"指本视图类别内全部） | 有 |
| 1 | 可标定目录 | 仅可写 CHARACTERISTIC（D2） | 无 | 有 |
| 2 | 标定名单 | 已登记工作清单，**行为完全不变** | 无 | 无 |
| 3 | 命令结果 | 不变 | — | — |
| 4 | 日志 | 不变 | — | — |

- 80 列窄屏校验：页签文字 4+5+4+4+2=19 个汉字 ≈ 38 列，加分隔约 46 列，
  80 列可容纳；compact 规则沿用现状。
- 视图 2「标定名单」即现有「标定」视图整体平移（视图号 1→2），
  行格式、Del/F4/F6/F3、按需重建时机全部保留。
- 状态栏第二行计数改为分类计数：
  `A2L <文件> | MODULE <名> | 观测 N · 可标定 N | 采样集合 N`。

## 4. 分类规则（D2 + D3，新增纯函数）

在 `tools/xcp_master/symbol_policy.hpp` 新增（纯函数、无 IO、可单测）：

```cpp
/** @brief 变量显示类别：观测 / 可标定。 */
enum class SymbolDisplayCategory { Observation, Calibratable };

/** @brief 按 A2L 类别与静态写入资格判定显示类别。 */
SymbolDisplayCategory ClassifySymbolForDisplay(const SymbolInfo& symbol);
```

判定规则：

1. `kind == Measurement` → `Observation`。
2. `kind == Characteristic` 且 `SymbolWriteUnsupportedReason(symbol)` 为空
   → `Calibratable`。
3. `kind == Characteristic` 且写入被静态策略拒绝（只读标记、非 VALUE/固定轴
   CURVE 形态、读资格不满足等）→ `Observation`（只读标定量，D3）。

要点：

- 采用**静态**写入资格（与现有预览行「标定」标记同一判据，
  `tools/xcp_master/main.cpp:1471-1507`），不含 DAQ/页等运行时状态；
  运行时拦截仍由标定表单/详情按现有机制显示原因，不新增隐式放行。
- 边界：既不可读也不可写的 CHARACTERISTIC（如不支持形态的 MAP）归入
  观测视图并标「不可读」，F3 详情给出原因——保证变量不"消失"（可见性优先）。
- 两个目录视图的候选集合**互斥且并集 = 现 find 候选全集**，
  搜索管线与 A2L 数据库接口零改动。
- STRUCTURE 仍不入候选（维持现状）。

## 5. 组件与架构改动点（文件级）

仅改 tools/xcp_master 内部 UI/模型，不改协议核心公共接口、CLI 参数、
thirdparty、FTXUI 获取方式。

| 文件 | 改动 |
|---|---|
| `tools/xcp_master/symbol_policy.hpp` | 新增 `SymbolDisplayCategory` / `ClassifySymbolForDisplay`（第 4 节） |
| `tools/xcp_master/tui_model.hpp` | ① `AllowsPreviewListAction`（:460-462，硬编码 `selected_view == 0`）改为 `AllowsVariableListAction(selected_view, list_focused)`：`!InCommandMode() && selected_view <= 2 && list_focused`；② 新增目录视图（可标定）焦点环 `CatalogFocusTarget{Search,List}` + `NextCatalogFocusTarget`（观测视图沿用三控件 `PreviewFocusTarget`，:415-427）；③ `NextViewIndex`（:408）本身与视图数无关，不改 |
| `tools/xcp_master/main.cpp` 组件树（:700-741） | ① 观测视图 = 现 preview_view 更名，列表数据源换为观测行模型；② 新增可标定目录视图 = 搜索框 + WindowedMenu（第二个实例，复用 `tools/xcp_master/windowed_menu.hpp` 虚拟化）；③ `view_content` Tab 扩为 5 子组件；④ `view_labels_`（:4292）改五项 |
| `tools/xcp_master/main.cpp` 滚动窗口 | `viewport_(4)`（:4216）→ `viewport_(5)`；RenderPanel 映射注释（:730-731）与实现改为 面板1→窗口3、面板2→窗口4；PgUp/PgDn 路由（:1248-1278）视图号平移 |
| `tools/xcp_master/main.cpp` 行模型 | 现 `preview_rows_/preview_labels_/preview_row_index_` 拆为两套：观测（沿用现字段名或更名 observation_*）与目录（catalog_*），各自 selected/window；`RebuildPreviewLabels`（:1726-1855）拆为按类别过滤的两次构建，共用 `BuildPreviewRows` |
| `tools/xcp_master/main.cpp` 增量刷新 | `UpdatePreviewLabel`（:1898-1914）泛化为对两套行索引分别刷新同一符号的行；`RecordObservationValue`（:1858-1869）触发双视图刷新 + 视图 2 激活时 RebuildCalibrationView |
| `tools/xcp_master/main.cpp` 键位路由 | CatchEvent（:1118-1301）按第 7 节视图表分派；F2（:1292-1298）进入视图 2 时 RebuildCalibrationView；`TakeFocusForView`（:1598-1620）扩为 5 分支 |
| `tools/xcp_master/main.cpp` 状态/提示栏 | 状态行计数（:1054-1068）与提示栏（:998-1043）按新视图号改写文案 |
| `tools/xcp_master/calibration_view.hpp` | **不改**（名单视图行格式与格式化器原样） |
| `tools/xcp_master/symbol_display.hpp` | 不改；观测行类型标签沿用「测量 / 特性」类别短名区分 MEASUREMENT 与只读 CHARACTERISTIC |
| `tools/xcp_master/project_file.hpp` | **不改**（observe[]/calibrate[] 语义不变） |

## 6. 数据流

### 6.1 搜索（共享搜索管线）

- `find` / 搜索框 Enter 仍走 `FindPreviewCandidates`
  （`tools/xcp_master/main.cpp:2555-2600`）→ `ApplyPreviewSearchResult`
  （:2511-2544），候选快照 `preview_symbols_` 保持一份。
- **两个目录视图共享同一搜索草稿与同一候选快照**：在任一视图搜索，
  两个视图同时按各自类别过滤刷新。理由：保留单一代际/修订号防乱序机制，
  避免双份 A2L 搜索与双份快照内存；TUI 命令语义（find 是全局命令）一致。
  （此为本方案的一个明确取舍，若你要求两视图独立搜索词，需增加一套
  过滤状态，可在评审时推翻。）
- 应用搜索结果时按 `ClassifySymbolForDisplay` 把候选分派到两套行模型，
  分别 Rebuild；展开集合 `expanded_preview_names_` 共享（符号只属于一个
  目录视图，无冲突）。

### 6.2 观测值刷新（热路径）

- 后台样本到达 → `RecordObservationValue` → 按符号行索引在**两套**行模型中
  增量刷新该符号占据的行（索引未命中即 no-op，沿用现机制）→
  视图 2 激活时 RebuildCalibrationView → PostEvent 重绘。
- 每帧渲染路径不变：两个 WindowedMenu 各自只构造可视行；
  分类过滤只发生在搜索应用/重建时（O(候选数)，用户触发，非每帧）。

### 6.3 登记联动

- 目录视图 Enter/F4 → 打开标定表单并自动登记（沿用现 F4 行为）→
  重建名单视图 + 刷新目录行「已登记」标记。
- 名单视图 Del / calmark / unmark → 同上联动。
- 目录行格式：`name | 值[单位]（旧值/已停止）或— | 已登记(若已登记) | 类型短标签`；
  观测行格式沿用现行 `name | 值 | 采(若watched) | 类型`，只读标定量类型
  标签显示「特性」类别以区别于「测量」。

## 7. 键位与焦点（按视图）

全局键不变：F2 视图循环（5 档）、F5 停止、F7 命令模式、Esc 返回、
模态期间键位屏蔽规则不变。

| 键 | 视图0 观测变量 | 视图1 可标定目录 | 视图2 标定名单（不变） |
|---|---|---|---|
| ↑↓ | 选行 | 选行 | 选行 |
| Enter | 原位展开/单次读取（现状） | **打开标定表单并自动登记**（=F4） | 打开标定表单 |
| F3 | 只读详情 | 只读详情 | 只读详情 |
| F4 | 标定表单（只读/测量项按现策略拒绝并说明） | 打开标定表单并自动登记 | 打开标定表单 |
| F6 | 观测成员切换（仅 MEASUREMENT；只读标定量拒绝并说明原因） | 拒绝并说明（DAQ 仅限 MEASUREMENT，协议限制） | 观测成员切换（现状） |
| Del | 无动作 | 无动作 | 移出名单 |
| Tab | 搜索→范围→列表 三控件环（现状） | 搜索→列表 两控件环（新增） | 视图级焦点（无子控件） |
| PgUp/PgDn | 列表内翻页（现状） | 列表内翻页 | 按页移动选择（现状） |
| 搜索框 Enter | 提交 find（共享） | 提交 find（共享） | — |

- 视图 3/4：PgUp/PgDn 翻滚动面板，窗口号 = 视图号（3/4），其余不变。
- `AllowsVariableListAction` 命中视图 0/1/2 后，CatchEvent 内按上表做
  视图级动作分派（现视图 1 专用分支 :1176-1204 平移为视图 2 分支）。
- 焦点落位：TakeFocusForView 五分支——视图 0/1 聚焦各自列表，
  视图 2 聚焦视图级 Renderer，视图 3/4 聚焦滚动面板。

## 8. 错误处理与边界

1. **空类别**：观测视图空 → 占位行「（当前范围没有观测变量）」；
   目录空 → 「（没有可写的标定量；只读特性在观测变量视图）」；
   占位行保持焦点（沿用现占位机制）。
2. **只读标定量在观测视图**：F6/F4 按现有策略函数拒绝并给出原因文本，
   不新增隐式放行；单次读取仍可用（读资格满足时）。
3. **不可读也不可写项**：归观测视图，行内状态显示不可读原因摘要，
   F3 看全文（第 4 节边界）。
4. **运行时写入拦截**（DAQ 活动、页事实）：目录仍收录（静态资格），
   表单内显示拦截原因，沿用现有临界区与确认门，不改写入安全链。
5. **A2L 失效符号**：名单视图保留 `symbol_valid=false` + Del 提示（现状）；
   目录/观测视图在下次 find 时自然重建。
6. **晚到样本**：符号已被搜索过滤掉时行索引未命中 → no-op（现机制）。
7. **终端过小**（<80×24）：现有禁用编辑/确认门槛不变；五页签宽度已校验。
8. **模态与视图切换**：模态打开期间 F2 屏蔽（现状）；关闭模态恢复
   原视图、筛选、选中身份与滚动位置（现机制，视图号平移后需回归验证）。

## 9. 测试方案（D4）

### 9.1 新增纯模型单测（tests/，Release 运行）

- `tests/xcp_master_symbol_policy_test.cpp` 增补 `ClassifySymbolForDisplay`：
  MEASUREMENT→观测；可写 VALUE→可标定；只读标记 CHARACTERISTIC→观测；
  CURVE/MAP/数据块等不可写形态→观测；不可读不可写→观测；
  两类别互斥且并集覆盖全部候选。
- `tests/xcp_master_tui_model_test.cpp` 增补：
  `NextViewIndex` 5 视图循环；`AllowsVariableListAction` 视图 0/1/2 真、
  3/4 假、命令模式假、未聚焦列表假；`NextCatalogFocusTarget` 两控件环。
- 行构建测试（可并入 `tests/xcp_master_preview_refresh_test.cpp`）：
  同一候选快照分类后两套行模型行数之和 = 候选数（未展开时）；
  双行索引增量刷新只动目标符号行。

### 9.2 既有测试更新清单

| 测试 | 原因 |
|---|---|
| `tests/xcp_master_tui_model_test.cpp` | AllowsPreviewListAction 签名/语义变更、视图数 4→5 |
| `tests/xcp_master_calibration_view_test.cpp` | 视图号 1→2 相关断言（如有） |
| `tests/xcp_master_preview_refresh_test.cpp` | 行模型拆分为二 |
| `tests/xcp_master_render_bench_test.cpp` | 两个虚拟化列表的帧耗时基准 |
| `tests/xcp_master_integration_test.cpp` / `tests/xcp_master_tcp_integration_test.cpp` | 视图标签/状态行/find 输出文案断言 |

### 9.3 人工终端验收（真实 ECU 或 XCPlite Slave）

1. 100×30 与 80×24 两档：F2 五视图循环、页签行不溢出、焦点落位正确。
2. 观测视图：MEASUREMENT 与只读特性同列、类型标签可区分；F6 对只读特性拒绝。
3. 目录视图：仅可写项；Enter/F4 打开表单并自动登记；「已登记」标记联动。
4. 名单视图：Del/F4/F6/F3 与现状一致；save/load 工程文件后名单恢复。
5. 共享搜索：任一视图搜索后两视图同步过滤；代际防乱序（快速连续搜索）。
6. 采样运行中切视图、模态打开时 F2 屏蔽、关闭模态恢复位置。
7. DAQ 运行时目录项写入被拦截且原因可见。

### 9.4 编译与记录

- `cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release`（先 clean），
  `-DLIBXCP_BUILD_TOOLS=ON`；实施完成后在 code-plan/ 出实施记录（含测试结果）。

## 10. 效果图（虚构数据，非运行截图）

| 图 | 文件 | 内容 |
|---|---|---|
| 01 | `code-plan/xcp_master_分视图_01_观测变量.svg` | 观测视图：MEASUREMENT+只读特性混列、范围页签、采样标记 |
| 02 | `code-plan/xcp_master_分视图_02_可标定目录.svg` | 目录视图：仅可写项、已登记标记、Enter/F4 入口 |
| 03 | `code-plan/xcp_master_分视图_03_标定名单.svg` | 名单视图：行为不变、视图号平移、五页签全景 |

配色与版式沿用 `code-plan/xcp_master_交互职责_01_变量列表.svg` 先例
（深色终端、青色选中、文字+颜色双标记）；颜色非像素级验收标准，
终端最终以字符单元排版。

## 11. 范围边界（不做）

- 不改协议核心（libxcp）公共接口、A2L 解析、传输层。
- 不改 CLI 参数、工程文件格式、calmark/save/load 语义。
- 不新增 STRUCTURE 候选、不做两视图独立搜索词（除非评审推翻 6.1 取舍）。
- 不动 thirdparty；不重构已完成代码的既有安全链（确认门/临界区/代际）。
- 本方案阶段不写任何程序代码。

## 12. 自我审查记录

- 占位符：无 TBD/TODO；所有改动点落到文件与行号。
- 一致性：D1–D4 与第 3/4/7/9 节逐条对应；视图号平移在 5/6/7/8 节同步。
- 边界：不可读不可写项、空类别、晚到样本、窄屏均已覆盖（第 8 节）。
- 歧义：「可写」明确为静态策略判据（第 4 节）；共享搜索为显式取舍（6.1）。
- 风险：双行模型使搜索应用时 O(2N) 重建——用户触发、非热路径，可接受；
  每样本刷新仍为 O(符号行数)。