# xcp_master 标定名单空视图修复 · 实施记录

> 对应问题：用户报告（m02770）「可标定目录 F6 登记后，标定名单里一个变量都没有」，测试命令
> `./xcp_master --a2l ./xcp_slave_demo.a2l --mode daq`。
> 本次只改 TUI 工具层（`tools/xcp_master/`）与对应测试；**不改 libxcp 库本体**。

## 1. 根因

标定名单视图的行数据（`calibration_view_rows_` / `calibration_view_labels_`）是一份**惰性快照**，
只在「进入视图 3」时由 `RebuildCalibrationView()` 重建：

- F2 循环切视图的分支里有 `if (view_selected_ == 3) RebuildCalibrationView();`；
- 但 `view_menu = Menu(&view_labels_, &view_selected_, view_options)` 直接绑定 `view_selected_`，
  **没有设置 `on_change`**——鼠标点击或方向键改标签时 `view_selected_` 已被 Menu 改写，却没人重建行数据。

而 F6 登记路径 `ToggleCatalogRegistration()` → `CalibrationMark()` 成功分支只调用了
`RebuildCatalogLabels()`，**不调用 `RebuildCalibrationView()`**（旧 F4 路径 `MarkCalibrationOnOpen()`
会同时重建两者，掩盖了这个缺陷）。因此：登记确实成功，但通过标签进入「标定名单」时看到的是仍为空的旧快照。

### 1.1 复现证据（用户数据集 `xcp_slave_demo.a2l`）

用一次性的 CliApp 探针（`.tmp/cli_app_probe.cpp`，`#define private public` 后包含 `main.cpp`，
不写入仓库）执行 F6 的同一逻辑链路：

```
preview_symbols=44 catalog_labels=13 selected=0
label[0]=cal.basic.real_32 | — | 特性/VALUE F32
after F6: calibrate_names=1 calibration_view_rows=0 labels=0
  name=xcp_slave_demo::cal.basic.real_32
  result: 已登记标定对象: xcp_slave_demo::cal.basic.real_32
after RebuildCalibrationView: rows=1 labels=1
  view: xcp_slave_demo::cal.basic.real_32 | CHARACTERISTIC/VALUE · FLOAT32_IEEE · 标量 | —
```

即「登记成功（`calibrate_names_` = 1）」而「标定名单视图行 = 0」。修复后模拟切视图：

```
after OnViewSelectionChanged: rows=1 labels=1
  switch-view line: xcp_slave_demo::cal.basic.real_32 | CHARACTERISTIC/VALUE · FLOAT32_IEEE · 标量 | —
```

（同一现象也在 `apa_complex.a2l` 上复现过：`calibrate_names_`=1、视图 rows 需手工重建才为 1。）

## 2. 改动

### 2.1 `tools/xcp_master/tui_model.hpp`（LF，+14）

- 在 `NextViewIndex()` 之后新增纯函数：

  ```cpp
  [[nodiscard]] inline bool ViewNeedsRebuildOnEnter(int view) noexcept {
      return view == 1 || view == 2 || view == 3;
  }
  ```

  语义：观测名单（1）/ 可标定目录（2）/ 标定名单（3）是「进入时才重建」的惰性快照；
  观测目录（0）文本由搜索应用、观测集合变化等触发点即时刷新，结果（4）/ 日志（5）为追加式面板。

### 2.2 `tools/xcp_master/main.cpp`（CRLF 保持，+46 / −10）

| 落点 | 改动 |
|---|---|
| `CliApp` 新增 `OnViewSelectionChanged()` | 按 `ViewNeedsRebuildOnEnter(view_selected_)` 分别调 `RebuildCalibrationView()` / `RebuildCatalogLabels()` / `RebuildWatchedLabels()`，再 `if (!input_mode_.InCommandMode()) TakeFocusForView();` |
| 顶层 `CatchEvent` 的 F2 分支 | 原 5 行「NextViewIndex → 逐视图 if 重建 → TakeFocusForView」整体替换为 `OnViewSelectionChanged()` |
| 视图标签 Menu 构造前 | `view_options.on_change = [this] { OnViewSelectionChanged(); };`（FTXUI `MenuBase::OnChange` → `App::PostEventOrExecute(on_change)`，只在选中项变化时触发） |
| `CliApp` 新增 `RequestCalibrationViewRefresh()` | `screen_ == nullptr` 时直接返回；否则 `screen_->Post(ftxui::Closure([this] { RebuildCalibrationView(); }))`（与 `SchedulePreviewRefresh()` 相同的 UI 线程排队模式） |
| `CalibrationMark` 成功分支 | `RebuildCatalogLabels(); RequestCalibrationViewRefresh();` |
| `CalibrationUnmark` 成功分支 | 同上（取消登记后名单也要同步） |

**为什么后台路径要 Post 到 UI 线程**：`calmark` / `calunmark` 命令在命令 worker 线程执行，而
`SelectedCalibrationViewName()`（main.cpp:1907 附近）是不持锁读取 `calibration_view_rows_` 的 UI 线程函数；
直接在 worker 线程 `RebuildCalibrationView()` 会与它产生数据竞争。经 `screen_->Post` 排到 UI 线程重建，
与 F6（UI 线程）路径共用同一段重建代码。`screen_` 为空（尚未进入 Run，例如工程配置预置阶段）时不排任务，
该路径原本就自己同步重建。

### 2.3 测试（LF，+14）

`tests/xcp_master_tui_model_test.cpp` 新增：

```cpp
TEST(ViewSelectionTest, RebuildOnEnterCoversListAndCatalogViewsOnly) {
    EXPECT_TRUE(ViewNeedsRebuildOnEnter(1));
    EXPECT_TRUE(ViewNeedsRebuildOnEnter(2));
    EXPECT_TRUE(ViewNeedsRebuildOnEnter(3));
    EXPECT_FALSE(ViewNeedsRebuildOnEnter(0));
    EXPECT_FALSE(ViewNeedsRebuildOnEnter(4));
    EXPECT_FALSE(ViewNeedsRebuildOnEnter(5));
    // 越界索引不触发任何重建：谓词只做编号比较，不访问视图数组。
    EXPECT_FALSE(ViewNeedsRebuildOnEnter(-1));
    EXPECT_FALSE(ViewNeedsRebuildOnEnter(6));
}
```

## 3. 测试结果

- `cmake --build cmake-build-release --target xcp_master XcpMasterSymbolPolicyTest -j 4`：成功。
- `XcpMasterSymbolPolicyTest`：**274/274 通过**（原 273，本次 +1）。
- `ctest -R "XcpMaster" -j 8`：**147/148 通过**；1 条失败 `ExampleXcpMasterUdp`
  的输出为「端口 5555 已被占用（疑似已有 XCP slave 在跑），请先停止」——**环境端口占用，与本次改动无关**。
  另有 1 条既有 Skipped（`AgIntegration/XcpMasterAgTest.ByteApiRequiresMultipleOfAg`）。
- 动态探针（用户数据集 `xcp_slave_demo.a2l`）：修复前 F6 后 `calibration_view_rows_=0` → 修复后
  `OnViewSelectionChanged()` → `rows=1 labels=1`，标签为
  `xcp_slave_demo::cal.basic.real_32 | CHARACTERISTIC/VALUE · FLOAT32_IEEE · 标量 | —`。
- 行尾：`tools/xcp_master/main.cpp` 仍为全 CRLF（5184 行）；`tui_model.hpp` / 测试文件仍为 LF；
  `git diff --numstat` 只对应实际改动，无整文件行尾翻转。

## 4. 未验证项

- 本环境无法开 PTY（`openpty` 报 `out of pty devices`），**未做真实终端交互冒烟**；
  尤其是 `screen_->Post(...)` 排队重建（F6 后自动刷新标定名单）在无界面探针里（`screen_` 为空）触发不到，
  仅有代码审查保证。建议在目标终端按以下路径人工确认：
  1. `xcp_master --a2l xcp_slave_demo.a2l --mode daq` 启动（未连接）；
  2. F2 到「可标定目录」，选中 `cal.basic.real_32`，按 F6 → 结果日志出现「已登记标定对象: xcp_slave_demo::cal.basic.real_32」；
  3. **用鼠标点击**「标定名单」标签（或方向键切标签）→ 应看到该变量一行（此前为空）；
  4. 再按 F6 取消登记 → 标定名单中该行消失（视图应自动刷新）；F2 循环切换同样正确。

## 5. README 更新（用户确认功能 OK 后）

用户反馈「功能 OK 了，更新 readme」，补充了本次修复对应的行为说明（纯文档，无代码改动）：

- `tools/xcp_master/README.md`
  - Calibration list 段：说明行数据在「进入视图（F2 或点击标签）」以及
    「F6 / `calmark` / `calunmark` 登记或取消登记」后按需重建；
  - Calibration directory 段：F6 登记/取消登记后 Calibration list 会同步刷新；
  - UI 键位段：补一句「顶部视图标签可点击，等效 F2；进入观测名单 / 可标定目录 /
    标定名单都会从当前状态重建行数据」。
- `README.md`：交互摘要补「顶部视图标签可直接点击（等效 F2）；进入三个名单/目录
  视图时按需重建行，F6 登记或取消登记后标定名单同步刷新」。

两份 README 均保持全 CRLF（首次替换引入的 2 个裸 LF 已修正），`git diff --numstat`
为 `README.md` 4/1、`tools/xcp_master/README.md` 7/7，无整文件行尾翻转。
