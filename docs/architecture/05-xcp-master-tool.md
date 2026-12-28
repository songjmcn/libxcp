# 05 xcp_master 工具

[返回索引](README.md) · [线程模型](diagrams/tool-runtime-threads.svg) · [命令确认时序](diagrams/tool-command-lifecycle.svg)

`xcp_master` 是一个独立进程中的终端 UI：它不启动 `xcplite`，也不复用 `examples/` 源码。它使用与库相同的 XCP 传输、会话和测量接口，额外加入 A2L 浏览、工程文件、可选 DAQ 观察，以及需要人工确认的标定流程。架构上的首要问题是**线程和 UI 状态各归谁**；功能清单以工具 README 为准。

## 线程与所有权

![xcp_master 运行时线程：UI 线程、命令 worker、传输接收线程、测量 worker、帧输出与辅助线程](diagrams/tool-runtime-threads.svg)

图源：[diagrams/tool-runtime-threads.mmd](diagrams/tool-runtime-threads.mmd)

| 执行上下文 | 主要对象 | 可以做什么 | 禁止做什么 |
| --- | --- | --- | --- |
| UI 线程 | `ScreenInteractive`、四个界面层、`TuiModel`/视图状态 | 读键盘、改界面模型、绘制；接收后台投回的闭包**重新在 UI 线程执行** | 直接等网络应答、直接 `recv`、长时间写成批 DAQ 解码、从后台线程读写视图模型 |
| 命令 worker | 单线程命令循环、`ConnectionController`，以及它对 `XcpMaster`/`MeasurementSession` 的串行控制调用 | 一次执行一条已入队命令，处理连接、上传、读内存、配置和写操作；结果用 `screen_->Post` 投回 UI | 直接操作 FTXUI 视图/模型；并发执行第二条能改变会话的命令 |
| 传输接收线程 | 每个 `TcpTransport`/`UdpTransport` 的接收循环 | 收帧/分派应答、事件、DTO；发现关闭条件 | 解析 A2L 符号、写表格、执行用户命令、等待 UI |
| 测量 worker | `MeasurementSession` 的解码队列 | 解码 DTO、查路由、物理换算、回调 `MeasurementFrame` | 阻塞传输接收；在无锁保护下改 UI 模型 |
| 帧输出辅助线程 | 采样批次投递 | 批量把新样本发布回 UI | 直接改共享视图状态 |
| 辅助线程 | 连接健康监控、`watch_thread_` 周期轮询 | 定时观察、触发状态命令或采样帧 | 越过命令队列直接改连接控制面 |
| MCAP 录制辅助线程 | `McapRecorder`（`record start` 后运行） | 从有界队列取出 DAQ 帧编码为 `xcp-daq-frame` 写入 MCAP 文件；`stop` 时收尾写 footer | 阻塞传输接收/测量 worker；在无锁保护下改 UI 模型 |

**UI 模型只在 UI 线程读写。** 后台线程不“拿锁直接改一行”；它构造要发布的数据/闭包，再通过 `screen_->Post` 投到 UI 线程。视图为空或应用尚未进入 UI 循环（例如从工程文件预置）时，有些初始化路径会同步重建；运行期的刷新则走同一个 UI 线程序贯执行，避免与 F6/F7 等输入事件交错。异步刷新还需核对所属连接/代际，不能把旧会话的测量结果回填到新会话。

`XcpMaster` 和 `MeasurementSession` 是**被多个线程共享的会话对象**，不是“命令 worker 的私有变量”：连接、上传和 DAQ 配置等控制调用由命令 worker 串行发起；传输线程可以在接收路径调用响应分派和 `OnDto`；测量 worker 再消费 DTO 并调用样本回调。图中把它们单独画出，是为了避免误读成“只归命令 worker 所有”。它们的生命周期由连接控制面管理，释放前必须先停止相关线程/回调。

测量数据到 UI 的路径为：传输线程 → `MeasurementSession::OnDto` 的**有界队列** → 解码 worker → `frame_output_thread_` → UI 投递 → 更新视图。这样即便 UI 正在等待用户输入或绘制慢，接收线程也不会被界面拖住；队列满时按测量会话的错误/统计策略报告丢样，而不是拿 UI 线程当缓冲区。

`watch_thread_` 是显式的周期轮询（默认 500 ms，与 DAQ 模式互斥）；DAQ 模式下不套用该间隔，样本由 ECU 事件触发。`watch` 在静态检查之外还要经 ECU 运行时能力验证；F6 只改变观测成员关系，不开始采样。

## 命令的确认与生命周期

![危险命令时序：UI 创建确认、Y/y 同意后入队、worker 消费许可并执行、结果回到 UI；Esc 撤销](diagrams/tool-command-lifecycle.svg)

图源：[diagrams/tool-command-lifecycle.mmd](diagrams/tool-command-lifecycle.mmd)

### 为什么不是“UI 里直接调用 `XcpMaster`”

连接、上传 A2L、写内存等都可能耗时数秒；在 FTXUI 回调里同步等待会冻结键盘/绘制。因此触发动作只做状态检查、构造命令和必要的确认，真正的执行交给命令 worker。高成本操作失败后让 UI 显示可读的结果，而不是把异常/超时吞在绘制路径中。

### 确认门（ConfirmationGate）

标定写入、会改变 DAQ 配置等有破坏性的动作需要**显式确认**：

1. UI 线程创建待确认请求；此时命令**尚未入队、尚未执行**。Enter 只打开/聚焦，不被当作同意。
2. 只有用户按 `Y`/`y` 才允许 Dispatch；UI 把命令入队并通知 worker。
3. worker 在真正执行前检查并消费这次许可，再把命令交给 `XcpMaster`/`ConnectionController`。许可不是 UI 的“布尔建议”，不能让另一条命令借用。
4. 用户按 Esc 或关闭模态时撤销未 Dispatch 的许可，不执行；已提交的执行不靠“关掉弹窗”来假装取消。
5. 执行结果（含失败）回到 UI 线程后才更新相关视图和日志。用户取消、无权限、过期目标或已被占用的确认请求都应给出明确结果。

`command_queue_` 一次只让一个命令运行；worker 忙时新请求被拒绝，而不是堆出多份同时修改连接/DAQ 的不可预期交错。命令队列的串行性是**会话控制面**的并发边界。

### 连接流程

- `Connect` / `Reconnect` / `SetEndpoint` 由 `ConnectionController` 编排，门面和测量会话在它管理的对象内重建；重连成功或主动断开后，必须刷新依赖当前连接状态的符号、标定名单和可用操作。
- TCP `auto` 的候选验证用**独立的新连接**做握手取证，验证连接全部关闭后，才在另一条新连接上建立正式会话。因此试连不是正式连接的一部分，也不能把“试连成功”的 ECU 状态当作已建立会话。
- 来自旧连接的迟到结果不能覆盖后来建立的连接；控制面要为连接/代际保留可核验的身份。UI 上的禁用/确认判断只是第一道门，worker 执行前仍要核对当前目标和状态。
- 工具不自动生成或执行 Seed&Key；也不绕过 ECU 的 page/运行时权限。A2L 的 `READ_WRITE`/地址信息仅是静态输入，最终仍以会话中的运行时能力与 ECU 应答为准。

## 数据面与 A2L

A2L 在工具中的路径是：本地文件或经 `UPLOAD` 得到的 ECU 数据 → 受控快照（TCP 路径先验证快照根权限）→ `A2lBridge` → A2L 数据库 → `A2lMeasurementDatabase` → 测量会话/标定表单。

- **A2L 目录/详情只查询元数据**，不会触发 ECU 读取，也不会开始观测。
- **标定写**必须同时满足静态 A2L 类型/可写性、当前会话的运行时页权限、显式确认和 worker 中的最后检查。支持范围刻意保守（例如只有经过验证的标量 VALUE 与固定轴 CURVE 单点；数组/结构体/MAP 等不支持时给出原因）。
- 标定表单写入前若需要保存旧值，由工具层编排备份/写入/读回/恢复；这条业务路径不改变传输或核心测量的线程边界。
- 数组样本只在完整转换成功后作为一份快照发布；失败时工具可以保留上一份**有效**快照并在界面标记陈旧，但核心 `MeasurementSample` 的 `valid=false` 仍表示这次失败，二者不能混为“新读到的好值”。
- 工具的错误文本会区分 A2L 不可信、端点冲突、wire profile 未决等来源（详见 [传输层与 TCP/IP](02-transport-tcp-ip.md) 和 [A2L 模块](03-a2l-module.md)），不靠异常文本推断应使用哪种分帧。

## 数据录制（MCAP）

DAQ 模式下，测量 worker 在调用样本回调后把 `MeasurementFrame` 推入 `McapRecorder`
的**有界队列**（默认 4096 帧，队列满时丢最旧帧并计数，不阻塞解码）；录制辅助线程
取出帧编码为 `xcp-daq-frame/1` 写入 MCAP。每个录制事件（event channel / DAQ list /
ODT）对应一个 MCAP Channel，带独立的 JSON Schema（`variables[]` 顺序即解码键序）。
录制原件保存 ECU 内存原始字节（raw）+ 换算后物理值 + A2L 内存元数据，A2L 原文作为
Attachment 保存；`stop`/断连/退出自动收尾写 footer。Foxglove 不能直接解码自定义编码
原件，需经独立转换工具 `xcp_mcap_export` 转为 JSON 编码 MCAP。详见
[tools/mcap_export/README.md](../../tools/mcap_export/README.md)。

## 主要故障边界

| 边界 | 正确处理 | 常见错误 |
| --- | --- | --- |
| UI 线程收到后台事件 | 用 `screen_->Post`/自定义事件进入 UI 序贯执行，并核对目标/代际 | 在 worker 里直接清空/重建视图列表 |
| 确认撤销与 worker 竞争 | 许可只能在 UI 同意后入队；worker 消费、目标改变即失效 | 仅把“用户点了 OK”存在 UI 变量里，无原子许可 |
| 队列忙 | 拒绝新命令并告知用户，保持一次一个控制命令 | 阻塞 UI 或并发重连/改 DAQ |
| 连接失败/重连 | 清理由该连接派生的状态；显示结构化结果 | 用上一次测量/符号列表冒充当前连接状态 |
| A2L 加载失败或有告警 | 失败不进入可用态；告警显式展示 | 空指针/半份数据库继续搜索配置 |
| 不可写的 A2L 特性 | 详情可读，写操作给拒绝原因 | 只凭 `READ_WRITE` 标志就发 WRITE |
| 后端线程停止 | 先停控制面和测量，再销毁对象；等异步回调/线程退出 | UI 退出时直接析构仍在跑的对象 |

相关专题：[A2L 模块](03-a2l-module.md) · [测量与 DAQ](04-measurement-daq.md) · [示例与测试](06-examples-and-tests.md)
