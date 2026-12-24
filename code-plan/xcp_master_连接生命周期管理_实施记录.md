# xcp_master 连接生命周期管理 · 实施记录

> 日期：2026-12-24；对应设计：[xcp_master_连接生命周期管理_方案.md](xcp_master_连接生命周期管理_方案.md)（已批准）。
> 范围：变更 2.1（连接生命周期控制器 + 连接命令/快捷键）与变更 2.2（断链查询接口 + 健康监控）。

## 1. 改动内容

### 1.1 库最小只读扩展（变更 2.2）

- `include/libxcp/command_executor.hpp` / `src/command_executor.cpp`
  - 新增 `[[nodiscard]] std::string CommandExecutor::TransportCloseReason() const;`
    （锁内复制 `m_transport_close_reason_`，线程安全；未关闭返回空串）。
  - 既有 `IsTransportClosed()` 保持原样。
- `include/libxcp/xcp_master.hpp` / `src/xcp_master.cpp`
  - 新增 `[[nodiscard]] bool XcpMaster::IsTransportClosed() const;`
    （`m_executor_ && m_executor_->IsTransportClosed()`，executor 为空返回 false）。
  - 新增 `[[nodiscard]] std::string XcpMaster::TransportCloseReason() const;`
    （`m_executor_` 为空返回空串）。
  - 仅新增只读查询，不改变会话状态机、不加回调，既有接口/语义零改动。

### 1.2 `tools/xcp_master/connection_policy.hpp`（新增，纯头文件逻辑）

- 常量：`kHealthFastTickMs = 200`、`kProbeIntervalMs = 1000`、`kProbeFailureThreshold = 2`。
- `enum class ConnectionState { Disconnected, Connecting, Disconnecting, Connected }`。
- `EndpointArguments ParseEndpointArguments(std::vector<std::string> args)`：
  必须恰好 2 个参数；host 非空；port 十进制 1..65535。
- `struct ConnectionStatusInput { state, host, port, endpoint_known, transport, loss_reason }`
  + `FormatConnectionStatus()`：Connected → "已连接 host:port（TCP）"；
  Disconnected 有 loss_reason → "未连接（连接丢失：…；F9 重连）"；
  endpoint_known → "未连接（目标 host:port）"；否则 "未连接（端点待嗅探）"；
  Connecting → "连接中…"；Disconnecting → "断开中…"。
- `enum class ConnectionSource { Effective, Request }` + `ChooseConnectionSource(has_effective)`：
  save 时 connection 段写实际生效快照还是待生效请求。
- `class LinkHealthPolicy`：`OnSuccess()` 清零、`OnFailure()` 连续失败 +1 且阈值 2 时
  首次返回 true（边沿触发只告警一次）、`OnSkipped()` 不计失败；已判丢失后再次
  `OnFailure()` 返回 false（不重复告警）。

### 1.3 `tools/xcp_master/connection_controller.hpp`（新增，连接控制器）

- 职责：连接生命周期状态机（Disconnected ↔ Connecting → Connected → Disconnecting →
  Disconnected）与对象所有权；构造后 **Disconnected、不发任何 I/O**（启动离线进界面）。
- 公开接口：`Connect()`、`Disconnect()`、`ReleaseAfterLoss()`、`Shutdown()`、`Cancel()`、
  `SetEndpoint(host, port)`、`State()`、`IsConnected()`、`HasSession()`、`Master()`、
  `Session()`、`Effective()`、`PendingRequest()`、`LastLossReason()`、`StatusText()`、
  `RecordProbeSuccess()`、`RecordProbeFailure(reason)`。
- `Connect()`：CAS Disconnected → Connecting；沿用既有连接流水线（显式传输配置 /
  嗅探 / TCP framing 协商 / 版本摘要 / Session 绑定 / 有效连接快照）；失败清理对象
  回 Disconnected（界面不退出）；成功后 `StartHealthMonitor()`。
- `Disconnect()`：停健康线程 → 停 DAQ（`StopDaq`）→ DISCONNECT → 释放对象 →
  Disconnected（主动断开不告警、不记 loss reason）。
- `SetEndpoint()`：仅 Disconnected 允许（connected/connecting 时拒绝，pending/effective
  不变）；成功后旧 `Effective()` 快照失效（`reset()`）。
- 健康监控（`HealthMonitorLoop`，独立线程）：
  - 每 200ms 快查 `Master().IsTransportClosed()` → 事件驱动路径判定断链（TCP 立即）；
  - 每 1000ms 经 `submit_command_("__probe__", false)` 入队一次 GET_STATUS 探活
    （遵守既有命令队列单 Outstanding 串行模型；忙时入队被拒不算失败）；
  - 判定丢失（`TriggerLinkLoss`）：CAS Connected → Disconnected、记录 `LastLossReason()`、
    一次性告警 `[告警] 连接丢失（异常断开）：…按 F9 重连，采样将自动恢复。`、
    入队 control 类 `__link_lost__`；
  - 边沿触发：`lost_` 置位后不重复告警。
- 线程安全：health 线程只读状态/入队；`Shutdown()`/`Disconnect()` 先 join 健康线程再释放
  对象（对象释放只在 worker 线程）。

### 1.4 `tools/xcp_master/cli_options.hpp`（新增）

- `struct Options` 从 main.cpp 平移至此（`cli_options.hpp` 纯数据结构 + `cli_options.cpp`？
  否 —— 只定义结构体），行为不变；供 connection_controller.hpp 与 main.cpp 共用。

### 1.5 `tools/xcp_master/main.cpp`（接入改造）

- `CliApp` 持有 `std::unique_ptr<ConnectionController> controller_`，删除原
  `measurement_session_` / `master_` / `effective_connection_` 成员；全文件
  `master_.` → `controller_->Master().`、`measurement_session_.` → `controller_->Session().`。
- 新增连接命令（Execute / PrintHelp / 帮助文案）：
  - `connect`：`ConnectCommand()` → `controller_->Connect()`；成功后清 `profile_configured_`，
    若 `resume_pending_` 则 `StartWatch(true)` 恢复采样；
  - `disconnect`：`DisconnectCommand()` → 若断开前在采样，置 `resume_pending_=true`；
  - `reconnect`：断开后重连（未连接时等价 connect），同样恢复采样；
  - `endpoint [host port]`：查询状态/待生效端点/最近生效端点；带参时
    `ParseEndpointArguments` 校验后 `controller_->SetEndpoint()`（仅未连接可改）。
- 快捷键（CatchEvent）：新增 F9（已连接 → `reconnect`，否则 `connect`）、F10（`disconnect`）。
- 状态栏：改用 `controller_->StatusText()` + 采样状态；帮助文案追加「连接」行。
- `RequireConnection(action)`：读/写/watch 等操作在未连接时友好拒绝
  （"未连接；无法<动作>。请先 connect（F9）。"），不再落到命令异常。
- 健康监控回调接线：`SubmitInternalCommand(command, control)`（worker 线程桥）；
  `__probe__` → `QueryStatus()` 成功 `RecordProbeSuccess()` / 异常 `RecordProbeFailure(msg)`；
  `__link_lost__` → 停采样（若在采样置 `resume_pending_`）→ `ReleaseAfterLoss()`。
- `CommandLoop`：非 `__` 前缀的用户命令成功且已连接 → `RecordProbeSuccess()`。
- `save`：connection 段按 `ChooseConnectionSource(controller_->Effective().has_value())`
  写 `Effective()` 或 `PendingRequest()`；`reset()` 后回退到请求值（版本字段 null）。
- 启动：`main()` 不再在启动阶段嗅探/连接；直接构造 `CliApp` 进入界面（方案 §11）；
  版本摘要改由界面结果面板展示。
- `~CliApp`：`StopWatch()` → `controller_->Shutdown()`（DISCONNECT + 关闭 transport）。

### 1.6 测试

- 新增 `tests/xcp_master_connection_policy_test.cpp`（10 用例）：
  端点参数解析（缺失/多余/空 host/非法 port/合法）、状态栏文案、save 来源、
  LinkHealthPolicy（阈值 2、边沿一次、成功清零、跳过不计失败）。
- 新增 `tests/xcp_master_transport_close_query_test.cpp`（6 用例）：
  TCP 已连接标志为 false；TCP 对端关闭 → 标志 true + 原因非空 + 新命令快速失败
  （非 Timeout）；**在途命令被 Transport 关闭以 Cancelled 唤醒**；新 Master 重建后
  标志回 false；UDP 本地 Close → true；UDP 对端静默 → false。
- 新增 `tests/xcp_master_connection_controller_test.cpp`（8 用例，真实 TCP 回环）：
  构造后 Disconnected 无 I/O 且 `Master()` 抛 `std::logic_error`、状态栏（给定端点/
  待嗅探）；显式 TCP Connect → Connected → Disconnect；连接失败保持可用可重试；
  SetEndpoint 连接中拒绝、断开后成功且旧 Effective 失效、重连命中新端口；
  TCP 对端关闭 → 200ms 快查判定丢失 → 告警 + `__link_lost__` → ReleaseAfterLoss →
  Connect 重连；探活失败阈值 2（单次不判定）；成功清零。
- 新增 `tests/xcp_master_connection_cli_test.cmake` + CMake 注册
  `XcpMasterToolConnectionCli`：`--help` 含 connect/disconnect/reconnect/endpoint、
  endpoint 的「仅未连接时可改」约束与「启动不连接」说明。
- `tests/CMakeLists.txt`：`XcpMasterSymbolPolicyTest` 源列表加
  `xcp_master_connection_policy_test.cpp`；新增目标 `XcpMasterConnectionTest`
  （连接控制器测试 + 断链查询测试 + `tcp_test_slave.cpp` + `udp_test_slave.cpp`，
  链接 `libxcp::libxcp libxcp::a2lbridge libxcp_measurement_adapter GTest::gtest
  libxcp_test_main Threads::Threads`，include 加 `tests/` 与 nlohmann_json）。

## 2. 实施中与方案的偏差（已同步修订方案）

- 方案原表述「在途/后续命令以 Cancelled 返回」经实测更正为：
  - **在途命令**（已发出、等待响应）被 `OnTransportClosed` 以 `Cancelled` 唤醒（既有语义）；
  - **关闭后新发起的命令**在发送侧快速失败，分类为 `TransportError`（"TCP 发送失败：
    通道已关闭…"），不是 `Timeout`、不静默成功（`RunCommand` 入口会清 `m_cancelled_`）。
  - 方案 §1.4 证据表与 §12.2 已按此更正；测试按新口径覆盖两条路径。
- 方案 §12.4 的 --help 文案引述「仅断开状态可修改」实现为英文说明
  "endpoint can only be changed while disconnected"（与既有帮助全英文一致）。

## 3. 编译与测试结果（Release）

- 清理后全量重建 `cmake-build-release`：成功（`cmake --build ... --target clean` 清理 458 文件 → `-j 8` 全量 439 步通过）。
- 全量 `ctest --test-dir cmake-build-release --output-on-failure -j 4`：**1515 通过 / 0 失败**（1 例 Disabled、2 例 Skipped；总耗时 142 s）。
- `XcpMasterSymbolPolicyTest --gtest_filter='*ConnectionPolicy*'`：10/10 通过。
- `XcpMasterConnectionTest`：14/14 通过
  （ConnectionControllerTest 8 + XcpMasterTransportCloseQueryTest 6）。
- `ctest -R "XcpMaster|ProjectFile|ProjectConnection|ProjectEffectiveConnection|ConnectionControllerTest|TransportCloseQuery|ConnectionPolicy|XcpMasterTool"`
  ：201/201 通过（1 例 AgIntegration 跳过）。
- `XcpMasterToolConnectionCli` 与 `XcpMasterToolHelp`：通过。

## 4. 遗留与说明

- 人工验收：交互式 TUI 下的 F9/F10 连接、`endpoint` 修改、断链告警与采样自动恢复
  （需真实 TTY + 对端）；自动测试已覆盖控制器/库层路径。
- 行尾：`tools/xcp_master/main.cpp` 保持 CRLF（2406 处 `\r\n`）；新增文件 LF；
  `tests/CMakeLists.txt` 保持 LF。
