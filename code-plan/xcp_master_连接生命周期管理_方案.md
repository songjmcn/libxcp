# xcp_master 连接生命周期管理方案

- 状态：**已批准**（2026-12-24 用户确认全部三项待定项，见 §2；按需求方
  「当前只分析，不做修改」指示，实现待用户明确启动）
- 日期：2026-12-24
- 范围：`tools/xcp_master`（TUI 工具层）+ libxcp 最小只读扩展（变更 2.2，§3.4：
  仅新增查询接口，不改任何既有接口/语义）；**不改 thirdparty**
- 需求来源（m00525）：
  1. 启动软件时不连接 ECU，进入界面后再由用户决定连接；
  2. 软件内提供连接 / 断开 / 重连操作；
  3. 软件内可重配置 IP 和 port，方便切换目标。
- 变更 2.1（m00698，2026-12-24）：**已连接（未断开）时禁止修改 IP/port，仅断开
  状态可改**；取代 m00620「连接中可改、reconnect 生效」决策。本次仅评估需求 +
  修订文档，不改代码。
- 变更 2.2（m00796，2026-12-24）：**连接健康监控 + 异常断开提醒**（方案 C：
  库最小只读透传 + 周期 GET_STATUS 探活 + 边沿触发告警）；异常断开同样记录
  resume_pending_，下次成功连接自动恢复采样。取代原 §10/§14/§15「无异步断链
  检测」限制。本次仅评估需求 + 修订文档，不改代码。

---

## 1. 现状分析（证据）

### 1.1 启动即连接的完整链路

`tools/xcp_master/main.cpp:4638–5419`，以下步骤**全部发生在进入 TUI 之前**：

| 步骤 | 位置 | 性质 |
|---|---|---|
| 参数解析 / 工程配置合并 | 4638–4664 | 纯本地 |
| 交互终端守卫 | 4665 | 非交互直接退出 |
| A2L 快照 / `A2lBridge::Load` / 全库检索建 DAQ 事件绑定 | 4695–4760 | 纯本地（重，约 1.6s/198k 符号） |
| `MeasurementSession` 构造 + `event_metadata` | 4760–4772 | 纯本地 |
| **传输层嗅探**（未显式指定 transport 时真实试连候选） | 4779–4940 | **网络 I/O** |
| `a2l_facts` 构造 | 4945–5078 | 纯 A2L 处理 |
| `ResolveTransportSelection` | 5085 | 纯本地 |
| 构造 Transport / XcpMaster，**`Connect()`** | 5100–5333 | **网络 I/O**（TCP auto 另有试连 5129–5310） |
| `MeasurementSession::Bind` + 版本取证 + cout 报告 | 5335–5392 | 网络派生 |
| `CalibrationPageFacts`（A2L OPTIONAL_CMD） | 5396–5401 | 纯本地 |
| `CliApp` 构造 + `PreloadFromProjectFile` + `Run()` | 5402–5414 | 进入界面 |
| 退出：`Stop()` + `Disconnect()` | 5415–5416 | 清理 |

关键事实：

- **连接失败直接退出**（5417–5419 `catch → cerr → return`），用户根本到不了界面；
  嗅探失败同样 `cerr` 退出（4802、4919）。
- TUI 命令表（2849–2916）**没有任何连接管理命令**；状态栏硬编码
  「已连接 host:port」（1073–1074）。
- `CliApp` 以**引用**持有 `XcpMaster& master_`、`MeasurementSession&
  measurement_session_`（ctor 650–666），对象在 `main()` 创建、`main()` 销毁。
- `save` 已有「未连接」退化分支 `ConnectionFromRequest`（3298–3301），注释明言
  「理论上 save 只在 TUI 里可用，连接失败时根本到不了界面」——新模型下该分支
  成为正常路径。

### 1.2 库级约束（已逐一验证，决定方案形态）

| # | 事实 | 证据 | 影响 |
|---|---|---|---|
| 1 | `XcpMaster::Connect()` 原生支持同实例重连：Reset 会话/DAQ 账本/版本证据 → `Open()` → `OnTransportReopened()`（注释明言修复「一次 Disconnect 后再也无法 Connect」） | `src/xcp_master.cpp:416–514` | 同端点重连**可以**复用对象 |
| 2 | Tcp/Udp `Open()` 幂等可重开；但端点配置构造期注入、运行期只读 | `include/libxcp/udp_transport.hpp:64–65,175`、`tcp_transport.hpp:102–104` | **改 IP/port 必须重建 Transport + XcpMaster** |
| 3 | `MeasurementSession::Bind` 一次性：重复绑定抛 `InvalidState`，无 Unbind；`Stop()` 不清绑定；`Prepare()` 要求已绑定且已连接 | `src/measurement/measurement_session.cpp:188–194,480–497,221–228` | 新 master 必须配新 session；构造顺序不变量 session → master(&session 作监听器) → Bind |
| 4 | `master_options.event_listener = &measurement_session` | `main.cpp:5106` | 重建 master 前必须先有新 session |
| 5 | `CancelPendingOperation()` 线程安全，唤醒阻塞等待使其以 `Cancelled` 返回；下次顶层命令前自动清标志 | `include/libxcp/xcp_master.hpp:301–316`、`src/xcp_master.cpp:628–632` | 可用于中断 connect 中的阻塞等待；**TUI 目前从未调用它**（grep 无匹配），本方案新增接线 |
| 6 | 命令在后台 worker 串行执行；非 control 命令在忙时拒绝；stop/quit/exit 置 `control_cancel_` 并取消确认门；每条非 control 命令开始时 `control_cancel_` 复位 | `main.cpp:2443–2517`（复位在 2498–2500） | connect 是慢操作，必须入队；stop 可中断 |
| 7 | `SniffTransport(plan, attempt)` 谓词逐候选执行，首胜即停、不重试；谓词异常按 Inconclusive 记录不外泄 | `tools/xcp_master/transport_sniff.hpp:260–277` | 取消可在谓词内短路（查 `control_cancel_` 直接返回 Inconclusive，不发 I/O），无需改嗅探组件 |
| 8 | DAQ `Prepare` 走确认门（FREE_DAQ 破坏性、不可恢复）；`profile_configured_` 每 session 一次性 | `main.cpp:4186–4211,4202–4206` | 断开必须停 DAQ；重连后运行时取证标志必须复位 |
| 9 | F6 是观测名单切换（`TogglePreviewWatch`/`ToggleCalibrationViewWatch`），采样启动是 `watch` 命令 | `main.cpp:1247–1261,3988–3992` | F6 名单准入离线可用；启动采样需连接门控 |

### 1.3 影响面核查

- CLI 冒烟测试 `tests/xcp_master_transport_inference_test.cmake` 只断言**进界面
  前**的参数层行为（TTY 守卫在 A2L 加载与任何网络动作之前），不受启动行为变更
  影响；`tests/xcp_master_config_option_test.cmake` 同理。
- 集成测试 `tests/xcp_master_integration_test.cpp`、
  `tests/xcp_master_tcp_integration_test.cpp` 直接用库 API + FakeSlave，不经过
  TUI 启动流程，不受影响。
- F2–F7 已占用；**F8–F12 空闲**（grep `Event::F` 仅 F2–F7）。

### 1.4 连接健康检测现状（变更 2.2 证据，已逐一验证）

| 层 | 现状 | 证据 |
|---|---|---|
| TCP 传输 | **有事件驱动断链检测**：对端 FIN（「对端已关闭连接（EOF）」）、RST（「TCP 连接被对端重置」）、流畸形/CTR 违约、socket 错误均使接收线程退出，置 `m_running_=false`（`IsOpen()` 变 false）并统一交付一次 `OnTransportClosed(reason)`；刻意不自动重连（会话绑定连接，重连由上层显式决策） | `src/tcp_transport.cpp:860–950`（FIN 891–916、RST 930–933、退出交付 941–950）、`include/libxcp/tcp_transport.hpp:18–23,59–61` |
| UDP 传输 | **无断链检测**：无连接，对端静默不产生任何事件；`OnTransportClosed` 仅本地 Close/致命 socket 错误触发；Windows ICMP 端口不可达上报被刻意关闭，错误「已忽略并继续接收」 | `include/libxcp/udp_transport.hpp:67–75,124–127`、`src/udp_transport.cpp:282–288,744` |
| 执行器 | `OnTransportClosed` 置关闭标志+记录原因+唤醒全部等待者；在途命令以 **Cancelled**（非 Timeout，刻意绕过 SYNCH 恢复）唤醒；关闭后新发起的命令在发送侧快速失败（**TransportError**，不静默成功、不落入超时）；有 `IsTransportClosed()` 查询但**无原因 getter** | `src/command_executor.cpp:463–476,510–522,817–830`、`include/libxcp/command_executor.hpp:163–164,196–201` |
| 会话/XcpMaster | **传输关闭不触发任何会话状态迁移**：`IsConnected()` 仅逻辑状态，异常断链后仍恒 true；`Session::Fail` 唯一调用点是 SYNCH 恢复失败；XcpMaster **不暴露**关闭标志/原因，`XcpMasterOptions` 无断链回调（`IEventListener` 仅 EV/SERV/DTO）；已有主动探针 `QueryStatus()`（GET_STATUS） | `src/xcp_master.cpp:701,1472`、`src/session.cpp:58–60,164–182`、`src/command_executor.cpp:903`、`include/libxcp/xcp_master.hpp:299,441–444`、`include/libxcp/command_executor.hpp:92–109` |
| TUI | **零接入**：main.cpp 对 `IsConnected`/`GetSessionState`/`QueryStatus` 零调用（grep 证实）；状态栏硬编码；无周期探活；命令失败仅被动 Say「命令执行异常」（2507）；轮询失败仅逐变量观测失败文本（3424–3453）；DAQ 帧循环无限期等待无超时，断流完全静默（4252–4262） | `tools/xcp_master/main.cpp:1073–1074,2507,3424–3453,4252–4262` |

结论：TCP 断链信息在传输层实时产生，但被「关」在执行器内部，公共 API 无门可入；
UDP 只能靠主动探活；TUI 无任何提醒。专业提醒：**DAQ 断流本身不能作为断链判据**
（事件通道可能合法地长时间无帧），正确信号是传输关闭事件或主动探针。

---

## 2. 已确认的设计决策（用户拍板）

| 决策点 | 结论 | 来源 |
|---|---|---|
| 已连接时修改 IP/port 如何生效 | **已连接（未断开）时禁止修改**：命令友好拒绝、配置不变、当前连接/采样不受影响；仅 Disconnected 状态可改，改后 connect 生效（变更 2.1，取代 m00620 原决策） | m00620 问答 → m00698 变更 |
| 断开前在采样，重连后如何处理 | **自动恢复采样**（重连成功后自动重走 watch 流水线，含重发 FREE_DAQ，不再弹确认框，结果面板明确告知） | m00624 问答 |
| 软件内重配置范围 | **仅 host/port**；传输类别/profile/对齐/版本仍由 CLI/配置文件决定（未显式指定 transport 时 connect 会重新嗅探，类别可随嗅探结果变化） | m00629 问答 |
| 测试方案 | **完整做**：纯逻辑单测 + FakeSlave 集成测试 + CLI 冒烟（§12 全部） | m00683 确认 |
| 快捷键 | **认可 F9=连接/重连、F10=断开** | m00683 确认 |
| 自动恢复语义 | **认可**：断开前在采样 → 下一次成功连接（connect 或 reconnect）即自动恢复 | m00683 确认 |
| 异常断开检测与提醒 | **方案 C**：库最小只读透传（TCP 即时，≤200ms）+ 周期 GET_STATUS 探活（UDP 兜底，连续 2 次失败判定）+ 边沿触发一次性告警；主动断开不告警 | m00796 问答 |
| 异常断开后的采样恢复 | **与主动断开同语义**：记录 resume_pending_，下次成功连接自动恢复（方案 C 内含，用户认可） | m00796 问答 |
| 库改动边界（变更 2.2） | **仅新增 3 个只读查询**（§3.4）；不改既有接口/语义/状态机，不加 Unbind、不加回调 | m00796 问答 |

专业提醒（已告知用户，记录在案）：自动恢复会重发 FREE_DAQ（清空 ECU 全部动态
DAQ 配置、不可恢复）。若 ECU 的 DAQ 资源可能被其他工具占用，自动重发存在冲突
风险；用户已在知情下选择该语义，列入 §15 已知风险。

---

## 3. 总体架构

### 3.1 新增组件

```
tools/xcp_master/
├── connection_policy.hpp      （新增，纯逻辑，header-only，仿 symbol_policy.hpp）
│     端点命令解析/校验、连接状态文案、save 连接来源选择规则、
│     链路健康判定 LinkHealthPolicy（连续失败计数/边沿触发，变更 2.2）
├── connection_controller.hpp  （新增，编排层，header-only inline，仿 transport_sniff.hpp）
│     ConnectionController：状态机 + 连接对象所有权 + connect/disconnect 流水线
│     + 健康监控线程（变更 2.2，§6.4）
└── main.cpp                   （修改：main() 瘦身 + CliApp 接线 + 命令/按键/状态栏）
```

纯逻辑与编排分离的理由：与现有 `symbol_policy.hpp` / `tui_model.hpp`（纯、可单测）
+ `transport_sniff.hpp`（编排、header-only）的既有模式一致；端点校验、状态文案、
save 来源规则可脱离网络单测。

### 3.2 ConnectionController

```cpp
/// @brief 连接状态（UI 线程原子读，worker 线程写）
enum class ConnectionState { Disconnected, Connecting, Connected, Disconnecting };

class ConnectionController {
public:
    ConnectionController(const Options& startup_options,
                         IMeasurementDatabase& event_bound_database,
                         const A2lBridge& bridge,
                         std::function<void(const std::string&)> say,
                         const std::atomic<bool>& control_cancel,
                         std::function<bool(const std::string&, bool)> submit_command); ///< CliApp SubmitCommand 桥（变更 2.2：探活/清理入队，内部命令不带标定参数）
    bool Connect();          ///< 完整连接流水线（§5），worker 线程调用
    void Disconnect();       ///< 停会话 + DISCONNECT + 释放对象（§6）
    bool SetEndpoint(std::string_view host, std::uint16_t port); ///< 仅 Disconnected 允许；状态+参数校验后更新待生效端点（§7）
    void Cancel();           ///< master_ 存在时调 CancelPendingOperation()（线程安全）
    void Shutdown();         ///< 退出清理：已连接则 Disconnect，幂等
    void ReleaseAfterLoss(); ///< 异常断开后 worker 清理：join 健康线程 + 释放对象（§6.4）；状态已 Disconnected
    const std::string& LastLossReason() const noexcept; ///< 最近异常断开原因（loss_mutex_ 保护；状态栏注记，§8.3）
    ConnectionState State() const noexcept;
    bool IsConnected() const noexcept;
    XcpMaster& Master();             ///< 仅 IsConnected() 后调用；否则抛 logic_error
    MeasurementSession& Session();   ///< 同上
    const std::optional<EffectiveConnection>& Effective() const noexcept;
    const TransportSelectionRequest& PendingRequest() const noexcept;
private:
    std::atomic<ConnectionState> state_{ConnectionState::Disconnected};
    std::unique_ptr<MeasurementSession> session_;
    std::unique_ptr<XcpMaster> master_;
    TransportSelectionRequest pending_request_;   ///< 待生效配置（endpoint 命令可改）
    std::optional<EffectiveConnection> effective_;///< 最近一次成功连接快照
    // ---- 变更 2.2：健康监控（§6.4）----
    void StartHealthMonitor();   ///< Connected 入口启动监控线程
    void StopHealthMonitor();    ///< Disconnect/ReleaseAfterLoss/Shutdown 释放对象前停线程并 join（防 use-after-free）
    std::thread health_thread_;  ///< 仅 Connected 期间运行：快查关闭标志 + 探活入队
    std::atomic<bool> health_stop_{false};
    LinkHealthPolicy health_policy_; ///< 纯判定（connection_policy.hpp，可单测）
    mutable std::mutex loss_mutex_;
    std::string last_loss_reason_;   ///< 健康线程写、UI 读，loss_mutex_ 保护
    // startup_options / event_bound_database / bridge / say / control_cancel 引用或副本
};
```

**所有权与生命周期（本方案最大的结构改动）**：

- `main()` 不再创建 Transport/XcpMaster/MeasurementSession；`CliApp` 构造函数
  改为接收 `const A2lBridge&` + `IMeasurementDatabase&`（event_bound），内部
  构造 `ConnectionController controller_` 成员。原 `XcpMaster& master_`、
  `MeasurementSession& measurement_session_` 引用成员删除，调用点改为
  `controller_.Master()` / `controller_.Session()`（master_ 10 处、
  measurement_session_ 8 处，见 §8 门控清单）。
- `A2lBridge` 仍由 `main()` 持有（寿命覆盖 CliApp）；`event_bound_database`、
  `event_metadata`、`CalibrationPageFacts` 仍在 `main()` 构造（纯 A2L，与连接
  无关），传入 CliApp。
- `~CliApp()`：先 `StopWatch()`（需要 Session），再 `controller_.Shutdown()`。
  `main()` 删除 5415–5416 的 Stop/Disconnect。

**统一重建模型（关键决策）**：每次 `Connect()` 都新建
`MeasurementSession` + `XcpMaster`（而非同端点复用旧对象）。理由：

1. 约束 #2：改端点本来就必须重建，统一路径消除「同端点/异端点」两套状态矩阵；
2. 约束 #3/#4：Bind 一次性 + 监听器构造顺序，重建天然满足不变量，无需给库加
   Unbind（变更 2.2 仅新增只读查询，见 §3.4，不触碰此边界）；
3. 对象构造成本相对网络 I/O 可忽略；代价是重连后 MeasurementSession 统计清零
   （列入 §15 已知限制）。

库虽原生支持同实例重连（约束 #1），本方案仍选统一重建——简单、单路径、无需 Unbind。

### 3.3 状态机

```
                Connect() 成功
  Disconnected ────────────────► Connected
      ▲    │                        │
      │    │ Connect()              │ Disconnect()
      │    ▼                        ▼
      │  Connecting ──失败/取消──► Disconnecting
      │    │                        │
      └────┴────────────────────────┘
  Reconnect() = Disconnect() + Connect()（同一 worker 命令内串行，无竞态）
  Connected ──健康监控判定链路丢失（§6.4）──► Disconnected（异常，记录 last_loss_reason_）
```

- 状态写：worker 线程为主；**唯一例外**是健康监控线程在链路丢失时原子置
  Disconnected（变更 2.2，§6.4 线程安全论证）；对象释放仍只在 worker。
  UI 线程原子读渲染状态栏。
- `Connecting`/`Disconnecting` 期间普通命令被现有「忙拒绝」机制挡住
  （2443–2484），stop 可中断（§10）。

### 3.4 库最小只读扩展（变更 2.2，方案 C 的 B 组件）

仅新增 3 个只读查询，**不改任何既有接口/语义/状态机**：

| 新增接口 | 位置 | 语义 |
|---|---|---|
| `std::string CommandExecutor::TransportCloseReason() const` | `include/libxcp/command_executor.hpp` | 锁内复制 `m_transport_close_reason_`；未观察到关闭时为空串 |
| `bool XcpMaster::IsTransportClosed() const` | `include/libxcp/xcp_master.hpp` | 透传 `m_executor_->IsTransportClosed()`（executor 成员见 xcp_master.hpp:1117–1118）；executor 不存在（未连接）时返回 false |
| `std::string XcpMaster::TransportCloseReason() const` | `include/libxcp/xcp_master.hpp` | 透传 executor 原因；executor 不存在时返回空串 |

设计边界与理由：

- **不加会话状态迁移**：传输关闭不改 Session 状态（避免波及恢复/解锁等既有
  语义）；链路丢失状态由 TUI ConnectionController 管理（§6.4）。
- **不加回调**：健康线程 200ms 轮询标志（纯内存读、零总线开销）延迟已足够；
  避免回调生命周期/线程重入复杂度。
- 标志语义「自上次成功 Open 以来已关闭」；`OnTransportReopened()` 复位（既有）；
  统一重建每次 Connect 新建对象，天然干净。
- UDP 对端静默**不会**置位该标志（传输层无事件）——必须靠 §6.4 主动探活。
- 按 AGENTS.md：新增接口须新增测试（§12.2）。

---

## 4. 启动流程改造（main() 瘦身）

| 原步骤 | 处置 |
|---|---|
| 参数解析 / 配置合并 / TTY 守卫 / 日志 / A2L 加载 / 事件绑定检索 / event_metadata / CalibrationPageFacts | **保留**（纯本地，离线进界面所需） |
| 嗅探块 4779–4940 | **迁入** controller Connect() 流水线（§5 步骤 2） |
| a2l_facts 4945–5078 | **迁入** Connect()（依赖嗅探后的 transport kind） |
| ResolveTransportSelection 5085 + 回填 options->host/port | **迁入** Connect()；不再改 options（options 是 CLI 快照，保持 const；待生效配置在 controller.pending_request_） |
| master_options / TCP auto 验证 / Transport+XcpMaster 构造 / Connect / Bind 5100–5335 | **迁入** Connect() |
| 版本取证 + cout 报告 5336–5392 | **迁入** Connect()；输出改走 Say()（结果/日志面板），不再 std::cout |
| CliApp 构造参数 | session/master 引用 → bridge 引用 + event_bound 数据库引用；effective_connection 参数删除（初始 nullopt） |
| PreloadFromProjectFile 5406–5413 | **保留**（不读写 ECU，离线可用） |
| 退出 Stop+Disconnect 5415–5416 | **删除**，由 ~CliApp → controller_.Shutdown() 接管 |
| catch → cerr 退出 5417–5419 | 保留兜底，但连接失败不再走到这里（Connect 在界面内报告失败，不退出） |

启动后界面初始状态：`未连接`，A2L 目录/观测名单/标定名单全部离线可用。

---

## 5. 连接流水线（Connect，worker 线程）

迁移原则：**原代码块原样搬运**（候选 master 构造参数、域内校验、strict/legacy
分支逻辑一律保留），只改三处：输出 cout/cerr → Say；失败 exit → 返回 false 留在
界面；增加取消检查点。

1. 状态检查：已连接 → Say「已连接；如需重连请用 reconnect」返回；否则
   `state=Connecting`，Say「开始连接…」；清除 `last_loss_reason_`（§8.3，变更 2.2）。
2. **嗅探**（仅 `!pending_request_.transport_explicit`）：
   - `SummarizeA2lEndpoint`（main.cpp:4613）+ `BuildDualSniffPlan`；无端点 →
     Say 诊断，`state=Disconnected`，返回 false（**不退出**）。
   - `SniffTransport(plan, attempt)`；attempt 谓词：
     - 先查 `control_cancel_` → 直接返回 `{entry, Inconclusive, "已取消", 0}`
       （不发 I/O；后续候选同样短路，循环快速结束）；
     - 否则按原实现建候选 transport+master → Connect → 版本校验 → Disconnect，
       记录三态；
     - 每候选 Say 进度（「嗅探 TCP host:port … 接受/拒绝/未决」）。
   - 胜出 → 回填 request（原 4923–4931 逻辑）；全败 → Say(FailureReport())，
     Disconnected，返回 false。
3. 构造 `a2l_facts`（原 4945–5078，按当前 transport kind 过滤）。
4. `ResolveTransportSelection(request, a2l_facts)`；失败 → Say 错误，
   Disconnected，返回 false。
5. `session_ = make_unique<MeasurementSession>(event_bound_database_)`；
   构造 master_options（version_policy 同原 5109–5119；
   `event_listener = session_.get()`）。
6. **TCP auto 分支**（原 5129–5310 原样迁移）：strict/legacy 候选验证；验证谓词
   同样先查 `control_cancel_` 短路；胜出回填 alignment/profile；strict_auto 另建
   正式 TcpTransport + XcpMaster + Connect（试连绝不复用）。
7. 非 auto：按 selection 建 Tcp/UdpTransport + `master_` → `master_->Connect()`。
8. `session_->Bind(*master_)`。
9. 版本取证 → `effective_ = MakeEffectiveConnection(selection, …)` +
   a2l_snapshot_root + preset_xcplite（原 5336–5366）；Say 版本摘要/冲突/
   「XCP on TCP/UDP 已连接: host:port」。
10. `state=Connected` + StartHealthMonitor()（变更 2.2，§6.4），返回 true。CliApp 侧随后复位 `profile_configured_=false`
    （新 session 必须重新取运行时证据，约束 #8）。

**异常兜底**：任一步抛异常 → 捕获 → `session_.reset(); master_.reset()`（master
析构尽力断开并关闭 transport）→ Say 错误 → `state=Disconnected` → 返回 false。
`effective_` 保持「最近一次成功连接」语义不变（§9 矩阵）。

---

## 6. 断开 / 重连 / 采样自动恢复

### 6.1 Disconnect（controller）

1. 非 Connected → 幂等返回。
2. `state=Disconnecting`。
3. `session_->Stop()`（若 Running；捕获异常并 Say，不阻断后续）。
4. `master_->Disconnect()`（捕获异常：库即使 DISCONNECT 命令失败也释放资源，
   Say 警告即可）。
5. StopHealthMonitor（变更 2.2，§6.4）→ `master_.reset(); session_.reset()`
   （统一重建模型）。
6. `state=Disconnected`，Say「已断开。」。`effective_` **保留**（save 仍可写最近
   一次实际生效配置）。

### 6.2 CliApp 命令编排

```
DisconnectCommand:
  was_sampling = DaqRunning() || watching_.load()
  StopWatch()                      // 现有：停 DAQ/轮询 + MarkObservationsStopped
  controller_.Disconnect()
  resume_pending_ = was_sampling   // 新成员：下次成功连接后自动恢复

ReconnectCommand:
  was_sampling = DaqRunning() || watching_.load()
  StopWatch()
  controller_.Disconnect()
  ok = controller_.Connect()
  if ok:
    profile_configured_ = false
    if was_sampling: StartWatch(/*auto_resume=*/true)
    else: resume_pending_ = false
  else:
    resume_pending_ = was_sampling  // 连接失败，留待下次成功连接

ConnectCommand:
  ok = controller_.Connect()
  if ok:
    profile_configured_ = false
    if resume_pending_: StartWatch(/*auto_resume=*/true); resume_pending_ = false

LinkLostCleanup（内部控制类命令，健康线程入队，变更 2.2）:
  was_sampling = DaqRunning() || watching_.load()
  StopWatch()
  controller_.ReleaseAfterLoss()   // join 健康线程 + 释放对象；状态已 Disconnected
  resume_pending_ = was_sampling   // 异常断开同样自动恢复
```

- 未连接时 `reconnect` 等价 `connect`（Disconnect 幂等）。
- `resume_pending_` 语义：断开前在采样（**主动断开或异常断开**，变更 2.2）→
  **下一次成功连接**（无论 connect 还是 reconnect）自动恢复；连接失败不丢标志。
  观测名单 `watched_` 全程保留。
- 四条命令（含内部 LinkLostCleanup）都在 worker 串行执行，与采样线程无竞态
  （StopWatch 先 join）。

### 6.3 自动恢复与确认门

`StartDaqWatch(bool auto_resume = false)`：

- `auto_resume=true`：**不创建 Confirm ticket**，Say「自动恢复采样：重发
  FREE_DAQ（断开前已授权）。」后直接走 `Clear/Add/Prepare/Start`；Prepare 前仍查
  `control_cancel_`（stop 可中止）；失败按现有路径记观测失败并 Say。
- `auto_resume=false`（手动 watch）：现有确认门流程**一字不改**。
- 轮询模式（`options_.mode != "daq"`）：StartWatch 本无确认门，自动恢复直接复用。

### 6.4 连接健康监控与异常断开提醒（变更 2.2，方案 C）

**定义**：非用户主动 disconnect/reconnect/quit 的断开均为异常断开（从站进程
退出、崩溃、拔线、流协议违约等）。

**双通道检测**（健康监控线程，controller 持有，仅 Connected 期间运行）：

| 通道 | 周期 | 机制 | 覆盖 |
|---|---|---|---|
| 快查标志 | 200ms | 读 `master_->IsTransportClosed()`（§3.4 透传，纯内存读、零总线开销） | TCP 全部断链形态（FIN/RST/畸形/错误），延迟 ≤200ms |
| 主动探活 | 1s | 经 submit_command 桥入队内部非 control 命令 `__probe__` → **worker 串行执行** `master_->QueryStatus()`（GET_STATUS，只读、DAQ 运行中安全） | UDP 对端静默（传输层无事件）+ 通用活性校验 |

**判定规则**（LinkHealthPolicy 纯逻辑，connection_policy.hpp，可单测）：

- 探活成功 → 连续失败计数清零；**任何用户命令成功同样清零**（本身就是活性证据）；
- 探活异常（Timeout/Cancelled/TransportError/RecoveryFailed）→ 连续失败 +1；
  **连续 2 次失败**判定链路丢失（防忙从站瞬态误报）；
- 探活入队被拒（worker 忙/队列非空，main.cpp:2457 既有规则）→ **跳过本轮、
  不计失败**（用户正活跃发命令，命令结果即活性证据）；
- 探活超时用库默认命令超时（t7）；UDP 最坏检测时延 ≈ 2 个探活周期 + 超时，秒级。

**丢失处理**（边沿触发：仅 Connected→Disconnected 迁移时触发一次，不重复告警）：

1. 健康线程：`state_=Disconnected`（原子）+ 记录 `last_loss_reason_`（TCP 取
   `TransportCloseReason()`，如「对端已关闭连接（EOF）」；探活路径为「连续 2 次
   GET_STATUS 探活失败」）；
2. 健康线程：Say 告警（Say 有 output_mutex_，线程安全，main.cpp:4354–4364）：
   「[告警] 连接丢失（异常断开）：<原因>。采样已停止；按 F9 重连，采样将自动恢复。」
3. 健康线程：经桥入队内部 **control 类**命令 `__link_lost__`（control 不受忙拒绝、
   push_front，main.cpp:2457–2462）→ **自身退出**（监控使命结束）；
4. worker 执行 LinkLostCleanup（§6.2）：StopWatch + resume_pending_ +
   ReleaseAfterLoss（join 健康线程——已退出，立即返回——再释放 master/session）。

**线程安全论证**（无 use-after-free、无命令并发）：

- 探活与清理都在 worker 串行执行，遵守单 Outstanding Command 模型；健康线程
  只做原子读/SubmitCommand/Say，**从不调用 master_ 命令接口**；
- 对象释放只在 worker（Disconnect/LinkLostCleanup/Shutdown），且释放前先
  StopHealthMonitor（置标志 + join）；健康线程循环体非阻塞（≤200ms tick），
  join 快速、与 worker 无互等，无死锁；
- 丢失触发后状态已 Disconnected：RequireConnection（§8.4）立即拒绝新用户命令；
  队列中残留 `__probe__` 执行时见非 Connected → 空操作跳过；
- 主动 Disconnect/Reconnect/Shutdown 路径同样先 StopHealthMonitor 再释放对象；
  **主动断开不告警**（仅健康检测路径触发）。

**常量**（connection_policy.hpp）：`kHealthFastTickMs=200`、`kProbeIntervalMs=1000`、
`kProbeFailureThreshold=2`。

**与自动恢复的关系**：异常断开与主动断开共用 resume_pending_ 语义（§6.2）；
F9 重连成功后自动恢复采样（含 FREE_DAQ 重发、面板告知，§6.3）。
**不做自动重连**：重连仍由用户触发（§14）。

---

## 7. 端点重配置（endpoint）

### 7.1 命令语义

| 形式 | 行为 |
|---|---|
| `endpoint` | 显示：当前状态、待生效端点（host:port 或「待嗅探/A2L」）、最近生效端点（若有）。**只读，任何状态可用** |
| `endpoint <host> <port>` | **状态门控（仅 Disconnected）** → 参数校验 → 更新 `pending_request_.host/port` → **清空 effective_** → Say「端点已更新为 host:port；connect 后生效。」 |

- 已连接时修改：Say「已连接，不能修改端点；请先 disconnect（F10）再修改。」
  **不改任何配置**，当前连接与采样不受影响（变更 2.1，m00698）。
- Connecting/Disconnecting 期间：endpoint 是普通命令，被现有 worker 忙拒绝机制
  挡住（§3.3），故实际可达状态仅 Disconnected/Connected，门控规则完备。
- 参数校验失败：Say 具体原因，**不改任何配置**。

### 7.2 校验规则（connection_policy.hpp 纯函数，可单测）

- host/port 必须成对（缺一拒绝，文案对齐 CLI「--host 与 --port 必须成对出现」）；
- host 非空；port 解析为整数且 1..65535（0、溢出、非数字拒绝）；
- 与 CLI 一致不做 IPv4 字面量强校验（`--host` 现状接受主机名，保持一致）。

状态门控（仅 Disconnected 可改）在 `ConnectionController::SetEndpoint` 内执行，
不属于纯参数校验；connection_policy.hpp 只负责参数解析/校验，保持可单测。

### 7.3 与嗅探/配置的关系

- `pending_request_` 构造时复制自合并后的 `options.transport_request`；endpoint
  命令使其 host/port 变为显式值（等效 CLI 显式端点）。
- 未显式指定 transport 时，connect 仍会重新嗅探；嗅探计划中 CLI/显式端点优先的
  既有规则（`BuildDualSniffPlan` 的 cli_host/cli_port 参数）不变——endpoint 设置
  的显式端点按该规则参与。
- 传输类别/profile/对齐/版本**不在软件内改**（决策 m00629）；改这些仍需改 CLI/
  配置文件后重启。

---

## 8. 命令、快捷键与界面显示

### 8.1 新命令表（并入 2849–2916 分派与 PrintHelp）

| 命令 | 作用 | 需要连接 |
|---|---|---|
| `connect` | 按待生效配置建立连接（含嗅探） | 否（本身即连接） |
| `disconnect` | 停采样 + DISCONNECT + 释放对象；保留名单/配置 | 否（幂等） |
| `reconnect` | disconnect + connect（+ 自动恢复采样） | 否 |
| `endpoint [host port]` | 查看/更新待生效端点（**修改仅断开状态**，§7） | 否 |

### 8.2 快捷键（F8–F12 空闲，取 F9/F10）

| 键 | 动作 |
|---|---|
| F9 | Disconnected → SubmitCommand("connect")；Connected → SubmitCommand("reconnect") |
| F10 | SubmitCommand("disconnect") |

- 走现有 SubmitCommand 队列；Connecting/Disconnecting 期间被「忙拒绝」挡住，
  stop 可中断。F8/F11/F12 保留不分配。
- 帮助行与按键提示同步更新。

### 8.3 状态栏（替换 1073–1074 硬编码）

| 状态 | 显示 |
|---|---|
| Disconnected | `未连接（目标 host:port）`；端点未显式定时 `未连接（端点待嗅探）`；**异常断开后** `未连接（连接丢失：<原因>；F9 重连）`（last_loss_reason_ 非空时；下次发起 connect 清除，变更 2.2） |
| Connecting | `连接中…` |
| Connected | `已连接 host:port`（取 effective_）+ 传输类别 |
| Disconnecting | `断开中…` |

其余行（A2L 名/MODULE/观测 N·可标定 M/采样集合 K、mode/run state）不变。
文案生成放 connection_policy.hpp 纯函数，可单测。

### 8.4 连接门控（RequireConnection）

新增 CliApp 辅助：未连接时 Say「未连接；无法<操作>。请先 connect（F9）。」
返回 false。在以下入口前置检查：

- 命令：`read`、`previewread`、`write`、`calread`、`calwrite`、`watch`；
- 按键路径：F4 标定表单提交写、观测视图启动采样（若触发 watch）。

**离线可用（不门控）**：list/find/info/more/remove/calmark/calunmark/callist/
save/help/endpoint（修改仅断开状态，§7）/connect/disconnect/reconnect/quit/stop、F6 名单切换、F3 详情、
F2 视图切换、工程文件预载。

门控后，原 10 处 `master_.` 与 8 处 `measurement_session_.` 调用点全部位于已门控
路径内，改为 `controller_.Master()/Session()` 访问器（未连接访问抛 logic_error，
由 CommandLoop 兜底捕获，正常路径不会触发）。

---

## 9. 数据流与持久化（save）

### 9.1 两个配置源

- `pending_request_`：用户意图（CLI/配置文件初值 + endpoint 命令修改）。
- `effective_`：最近一次**成功连接**的完整快照（端点/profile/对齐/版本证据/
  endpoint_from_a2l/a2l_snapshot_root/preset）。

### 9.2 生命周期矩阵

| 事件 | pending_request_ | effective_ |
|---|---|---|
| 启动 | CLI+配置文件合并值 | nullopt |
| connect 成功 | 不变 | 新快照 |
| connect 失败/取消 | 不变 | 不变（仍是最近成功快照） |
| disconnect | 不变 | **保留** |
| 异常断开（链路丢失，§6.4） | 不变 | **保留**（端点未变，最近成功证据仍有效） |
| endpoint 修改（仅 Disconnected，§7） | host/port 更新 | **清空**（意图已变，旧证据不再代表目标） |

### 9.3 save 来源规则（connection_policy.hpp 纯函数）

```
effective_ 有值 → ConnectionFromEffective(effective_)   // 实际生效配置
否则           → ConnectionFromRequest(pending_request_) // 请求原值，版本 null
```

- 首次连接前 save：写请求值（版本 null）——现有退化分支（3298–3301）成为正常
  路径，语义不变。
- endpoint 修改后、下次 connect 成功前 save：写新请求值（版本 null）；connect
  成功后 save 写新实际生效值。**不混合两个来源**（避免工程文件出现不一致组合）。
- `DaqRunning` 期间拒绝 save 的现有规则不变。

---

## 10. 错误处理与取消

| 场景 | 处理 |
|---|---|
| 嗅探无端点/全败 | Say 诊断（FailureReport），Disconnected，**留在界面**可改 endpoint 重试 |
| Resolve/构造/Connect 抛异常 | 捕获 → 释放对象 → Say 错误 → Disconnected；可重试 |
| connect 期间按 stop / F5 | 现有 control_cancel_ 置位 + **新增** controller_.Cancel() → master_->CancelPendingOperation()（约束 #5，线程安全）；嗅探/验证谓词查标志短路；阻塞 Connect 以 Cancelled 唤醒 → 清理 → Say「连接已取消」→ Disconnected |
| disconnect 时 DISCONNECT 命令失败 | 库仍释放资源；Say 警告；状态照常 Disconnected |
| 从站主动断开/链路死亡 | **健康监控检测**（变更 2.2，§6.4）：TCP ≤200ms（关闭标志）、UDP 秒级（连续 2 次探活失败）；边沿触发一次性告警 + 状态栏注记 + 自动清理（停采样、记 resume_pending_）+ 提示 F9 重连 |
| 探活瞬态失败（忙从站） | 连续 2 次失败才判定；单次失败/用户命令成功即清零；入队被拒跳过不计失败（§6.4） |
| 健康监控线程生命周期 | Connected 入口启动；Disconnect/丢失清理/Shutdown 前 StopHealthMonitor（join），无残留线程（§6.4） |
| 未连接执行需连接命令 | RequireConnection 友好拒绝（§8.4），不再落到「命令执行异常: InvalidState」 |
| 已连接时 endpoint 修改 | SetEndpoint 状态门控拒绝（§7）：配置不变、连接/采样不受影响 |
| quit/exit 时仍连接 | ~CliApp → StopWatch + Shutdown（DISCONNECT + 关闭 transport），与现退出语义一致 |

---

## 11. 兼容性影响

- **CLI 参数不变**：--host/--port/--transport/--tcp-profile/--a2l/-c 等语义不变，
  只是从「启动即连」变为「启动配置初值」。
- **行为变更（有意）**：启动不再嗅探/连接；连接失败不再退出进程；版本摘要从
  stdout 移入界面结果面板。TUI 本就要求交互终端（TTY 守卫），不存在依赖启动即连
  的脚本用法，故**不加 --connect 兼容开关**（§14）。
- **现有测试**：§1.3 已核查，CLI 冒烟与库级集成测试均不受影响；实施后全量回归
  确认。
- **CliApp 构造函数签名变化**：工具内部类，无外部消费者。
- **库**：变更 2.2 仅新增 3 个只读查询（§3.4），不改既有接口/语义/状态机；
  Bind 一次性仍以统一重建绕过，不加 Unbind。**thirdparty**：零改动。

---

## 12. 测试方案（主动提供，待用户确认取舍）

### 12.1 新增纯逻辑单测 `tests/xcp_master_connection_policy_test.cpp`

- endpoint 解析/校验：成对、空 host、port 0/65536/非数字/溢出、合法值；
- 状态文案：四状态 × 端点已知/待嗅探；
- save 来源规则：effective 有/无 × endpoint 修改前后。
- 链路健康判定（LinkHealthPolicy，变更 2.2）：成功清零、失败 +1、阈值 2 判定、
  边沿触发只告警一次、入队被拒不计失败、用户命令成功清零。

### 12.2 库新增查询接口测试（变更 2.2，AGENTS.md 新接口须配测试）

新增 `tests/xcp_master_transport_close_query_test.cpp`（FakeSlave + loopback，
与现有集成测试同夹具模式）：

1. 连接成功后 `IsTransportClosed()==false`、reason 空；
2. FakeSlave 主动关闭 TCP → 标志变 true、reason 非空（含「对端已关闭连接」）；
   在途命令（已发出、等待响应中）以 Cancelled 唤醒（既有语义回归）；
   关闭后新发起的命令快速失败（TransportError，不得为 Timeout 或静默成功）；
3. 重连（新对象）后标志回 false；
4. UDP 本地 Close → 标志 true；UDP 对端静默 → 标志仍 false（证明探活必要性）。

### 12.3 新增控制器集成测试 `tests/xcp_master_connection_controller_test.cpp`

按 `tests/xcp_master_integration_test.cpp` 的 FakeSlave + loopback 夹具模式搭建
（现有 FakeSlave 为测试内联定义，新测试按相同模式自建，不改现有测试）：

1. 构造后 Disconnected，FakeSlave 零命令（证明启动不连接）；
2. Connect → Connected，观察到 CONNECT/GET_STATUS，session 已绑定；
3. Disconnect → DISCONNECT 已发、transport 关闭、对象释放、Disconnected；
4. 同端点 reconnect → 新 CONNECT 成功（统一重建路径回归）；
5. Disconnect → SetEndpoint 换端口 → Connect 命中新端口（双端口 FakeSlave）；
6. 无监听端点 Connect 失败 → Disconnected + 错误报告；启动 FakeSlave 后重试成功；
7. DAQ 运行中 Disconnect → 先 StopDaq 后 DISCONNECT；
8. save 来源：effective 有值写实际值；SetEndpoint 后写请求值（版本 null）；
9. 取消：置 control_cancel_ 后嗅探谓词短路、不发 I/O（纯谓词级断言；完整
   connect 中途取消列人工验收）。
10. 已连接时 SetEndpoint → 拒绝、pending/effective 均不变；Disconnect 后
     SetEndpoint → 成功（变更 2.1 状态门控）。
11. TCP 异常断开：FakeSlave 关闭连接 → 健康监控判定 → Disconnected + 丢失原因 +
     一次性告警；断开前在采样 → resume_pending_ 置位；reconnect → 自动恢复
     （变更 2.2）；
12. UDP 探活：FakeSlave 停止响应 → 连续 2 次探活失败 → 同丢失路径；单次失败后
     恢复响应 → 不告警（防误报）；
13. 主动 disconnect → 无告警、无丢失原因；
14. 探活与用户命令串行：长命令执行期间探活入队被拒不计失败；命令成功后失败
     计数清零。

### 12.4 CLI 冒烟扩展

新增 `tests/xcp_master_connection_cli_test.cmake`（或并入现有 inference 脚本）：
--help 含 connect/disconnect/reconnect/endpoint 说明，且 endpoint 说明注明
「仅断开状态可修改」；现有四条参数层不变量保持。

### 12.5 回归

release 全量 ctest（重点全部 `xcp_master_*`）；按 AGENTS.md 编译前先 clean。

---

## 13. 人工验收清单（TUI，真实/仿真 ECU）

1. 仅 --a2l 启动 → 离线进界面，状态「未连接」，无嗅探输出；list/find/F2/F3/F6 可用。
2. F9/connect → 结果面板嗅探进度 → 已连接，状态栏端点/类别，版本摘要入面板。
3. watch 采样中 disconnect → 采样停、状态未连接；reconnect → 「自动恢复采样」
   提示 + 采样恢复（FREE_DAQ 重发）。
4. 已连接时 endpoint 新值 → 拒绝修改、配置不变，当前连接/采样不受影响；
   disconnect → endpoint 新值成功 → connect → 新端点生效（断开前在采样则自动
   恢复）；save → 文件为新 host/port。
5. connect 到无监听端点 → 失败报告、留在界面；endpoint 修正后重试成功。
6. 嗅探/connect 中途 stop → 快速取消，状态未连接，无残留线程。
7. 首次连接前 save → 请求值、版本 null。
8. 已连接 quit → 干净 DISCONNECT。
9. 未连接 read/write/calwrite/watch → 友好拒绝，不崩溃。
10. 轮询模式（--mode poll）重复 3/4，自动恢复走轮询路径。
11. TCP 已连接，杀从站进程（或拔网线）→ ≤200ms 告警 + 状态栏「连接丢失」、
     采样停止；F9 重连 → 采样自动恢复（变更 2.2）。
12. UDP 已连接，从站停止响应 → 秒级告警（2 次探活失败）；恢复响应后重连成功。
13. 主动断开（F10）→ 无告警；quit 后无残留线程（健康监控已 join）。

---

## 14. 范围边界（本次不做）

- 软件内改传输类别/profile/对齐/版本（仅 host/port，决策 m00629）；
- `--connect` 启动自动连接兼容开关（交互终端专用工具，无脚本用法）；
- **自动重连**（无人值守周期重试）：重连仍由用户 F9/命令触发；健康探活与告警
  已按变更 2.2 移入范围（§6.4）；
- Unbind 与任何既有库接口/语义改动、thirdparty 改动（变更 2.2 仅新增只读查询，
  §3.4）；
- F8/F11/F12 分配；连接参数图形化编辑面板。

---

## 15. 风险与已知限制

| 项 | 说明 | 缓解 |
|---|---|---|
| 自动恢复重发 FREE_DAQ | 清空 ECU 动态 DAQ 配置、不可恢复；若他工具占用 DAQ 资源会冲突 | 用户知情选择（m00624）；结果面板明确告知；stop 可中止 |
| 探活误报（忙从站瞬态超时） | 可能误判链路丢失并停采样 | 连续 2 次失败阈值 + 用户命令成功清零（§6.4）；误判代价低：F9 重连 + 自动恢复 |
| UDP 断链检测时延 | 传输层无事件，只能靠探活 | 秒级（2 周期 + 超时）；TCP 不受影响（≤200ms） |
| 探活总线开销 | 每秒 1 次 GET_STATUS | 只读单包、可忽略；worker 忙时自动跳过 |
| 统一重建清零 session 统计 | 重连后 MeasurementSession 统计从零开始 | 文档告知；观测名单/标定名单不受影响 |
| 嗅探时延后移 | 首次 connect 承担原启动时的嗅探耗时 | 进度入面板、stop 可取消；总工作量不变 |
| endpoint 后 save 版本为 null | 下次 connect 成功前工程文件无版本证据 | 与现有退化语义一致；connect 后 save 补全 |

---

## 16. 设计自审记录

- 占位符：无 TBD/待定项；用户决策已落定（§2，含变更 2.1）。
- 一致性核对：
  - effective_ 矩阵（§9.2）与 save 规则（§9.3）、endpoint 清空语义（§7.1）一致；
  - 变更 2.1（m00698）：endpoint 状态门控已在 §3.2/§7/§8.1/§8.4/§9.2/§10/§12/§13
    同步落地，「已连接可改、reconnect 生效」旧语义全部清除，无残留矛盾；
  - resume_pending_ 在 connect/reconnect 两路径消费一致（§6.2），失败保留；
  - 门控清单（§8.4）覆盖全部 master_/session_ 调用点（10+8 处，§1.2/§3.2）；
  - 统一重建（§3.2）与 Bind 一次性/监听器顺序约束（#3/#4）自洽，无需 Unbind
    （变更 2.2 只读查询不触碰此约束）；
  - 取消接线（§10）复用 control_cancel_ 现有生命周期（2498–2500 复位），新增
    Cancel() 仅在 stop 路径调用，不影响普通命令。
- 范围边界：§14 明确排除项与需求三点一一对应，无越界。
- 歧义检查：「重连后自动恢复」明确为「下一次成功连接」（含 connect），失败不丢
  标志；变更 2.1 后「修改端点」明确仅 Disconnected 可达（Connecting/Disconnecting
  被忙拒绝机制挡住），已连接修改一律拒绝且不影响当前连接/采样。
- 用户确认（2026-12-24，m00683）：§12 测试方案完整做、§8.2 F9/F10 键位认可、
  §6.2 resume_pending_ 对 connect 同样生效的语义认可。三项待定项全部落定，
  无遗留开放问题。
- 变更 2.1（2026-12-24，m00698）：已连接禁止修改端点、仅断开状态可改；本次仅
  评估需求 + 修订文档，未改任何代码。与自动恢复语义正交：disconnect（记录采样
  状态）→ endpoint → connect 仍自动恢复，流程衔接自然。
- 变更 2.2（2026-12-24，m00796）：连接健康监控 + 异常断开提醒（方案 C）并入；
  本次仅评估需求 + 修订文档，未改任何代码。一致性核对：
  - 范围边界已在头部/§3.1/§3.2/§3.4/§11/§14 同步：「库零改动」旧表述全部清除，
    仅允许 3 个只读查询，不改既有接口/语义；
  - 状态机（§3.3）唯一健康线程状态写与 §6.4 线程安全论证自洽：对象释放只在
    worker、释放前 StopHealthMonitor，无 use-after-free；
  - resume_pending_ 扩展到异常断开，与 §6.2/§6.4/§13 一致；主动断开不告警；
  - 探活经 worker 串行队列，遵守单 Outstanding；入队被拒不计失败、用户命令成功
    清零、连续 2 次失败阈值防误报；
  - 新接口有专项测试（§12.2），控制器集成覆盖 TCP/UDP/防误报/串行（§12.3）；
  - §10/§14/§15「无异步检测」旧限制表述全部替换，无残留矛盾。
