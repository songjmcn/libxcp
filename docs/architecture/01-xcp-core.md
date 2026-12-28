# 01 XCP 协议核心

[返回索引](README.md) · [核心类图](diagrams/xcp-core-classes.svg) · [命令时序](diagrams/xcp-command-sequence.svg) · [会话状态](diagrams/xcp-session-state.svg)

这一层把“XCP 会话中当前允许做什么”和“这一串字节属于哪条命令”管清楚。它不决定 TCP 怎样分帧，也不读取 A2L 文件。入口是 `XcpMaster`，会话事实保存在 `Session`，命令收发由 `CommandExecutor` 串行化。

## 核心对象与关系

![XCP 核心类图：XcpMaster、Session、CommandExecutor、MemoryAccess 与传输/测量边界](diagrams/xcp-core-classes.svg)

图源：[diagrams/xcp-core-classes.mmd](diagrams/xcp-core-classes.mmd)

| 对象 | 角色 | 与其他对象的关系 |
| --- | --- | --- |
| `XcpMaster` | 对调用方暴露的命令门面，也是资源所有者 | 持有 `Session`、`CommandExecutor`、`MemoryAccess`、传输和测量相关对象；本身不解析字节 |
| `Session` | 会话状态机与协商参数 | 记录当前状态、单一 Outstanding 命令、CONNECT 协商结果、失败原因、地址粒度/字节序等会话级事实 |
| `CommandExecutor` | 命令串行化、发送、等待、响应匹配、超时/恢复 | 实现 `IPacketListener` 接收传输回调；引用 `Session` 与 `IXcpTransport`，调用编解码器 |
| `CommandCodec` | 请求编码 | 把命令及参数编为 XCP Packet；不发送、不等待响应 |
| `ResponseParser` | 响应解析 | 把接收到的 Packet 解析为响应结构；不拥有传输 |
| `MemoryAccess` | UPLOAD / DOWNLOAD / 标定读写等内存命令 | 通过 `CommandExecutor` 发命令，按 `Session` 的协商参数计算地址/宽度 |
| `VersionResolver` | 协议层与传输层版本裁决 | 以 CONNECT、探测证据、策略及可选 A2L 事实作输入；输出独立快照与冲突记录 |
| `IXcpTransport` / `IPacketListener` | 传输边界 | 传输只交完整 Packet；执行器把响应和事件分派给对应的等待者/监听器 |
| `IEventListener` | 异步事件出口 | `OnEvent`、`OnService`、`OnDto`；在接收线程或测量 worker 上触发，使用者必须处理线程切换 |
| `IMeasurementDatabase` | A2L 无关的测量窄接口 | 由测量会话使用；A2L 适配器另行实现，核心不直接包含 A2L |

## 一条命令的生命周期

![命令时序：占用唯一 pending 槽、发送、接收匹配响应、清除槽并唤醒](diagrams/xcp-command-sequence.svg)

图源：[diagrams/xcp-command-sequence.mmd](diagrams/xcp-command-sequence.mmd)

1. **提交**：调用方经 `XcpMaster` 进入执行器；执行器在 `Session` 占用唯一的 pending 槽。若已有命令在途，不能悄悄覆盖前一条，应按会话约束拒绝。
2. **编码并发送**：`CommandCodec` 生成请求 Packet，传输层负责添加 TCP Frame 或 UDP Header，调用线程等待响应或超时。
3. **接收**：传输接收线程把完整 Packet 交给 `CommandExecutor::OnPacketReceived`。执行器在短临界区内取出 pending 上下文，用 `ResponseParser` 匹配后清除槽，再唤醒等待线程。
4. **返回**：成功时返回解析结果；超时、通道错误或明确错误响应按恢复策略处理，不能把“超时”当成空响应。
5. **恢复**：支持 SYNCH 恢复的场景下发送同步请求并等待同步确认；恢复失败进入 `Failed`，保留失败原因，业务命令在 `Reset()` 前不可继续。

这里有两个重要的并发约束：

- **单 Outstanding 命令是状态不变量，不只是调用建议。** 响应到达时必须能唯一归属，因此 `Session` 的 pending 槽由开始发送的路径占用，由匹配响应、失败或重置清理。
- **等待时不持有会阻塞接收线程的锁。** 接收线程必须能在等待线程睡眠时取得 pending 上下文并唤醒它；用户事件回调也不能长期占用核心内部锁。

## 会话状态

![会话状态图：Disconnected → Connecting → Connected，故障进入 Failed，SYNCH 恢复经过 Recovering](diagrams/xcp-session-state.svg)

图源：[diagrams/xcp-session-state.mmd](diagrams/xcp-session-state.mmd)

- `Disconnected` 是唯一初始状态；`BeginConnecting()` 只能从这里进入 `Connecting`。
- CONNECT 响应被接受后进入 `Connected`，才允许业务命令。协商参数（例如 MAX_CTO/MAX_DTO、字节序、地址粒度）是该会话的事实，不能跨连接复用。
- `Connected → Disconnecting`，DISCONNECT 完成后回到干净的 `Disconnected`。
- 命令超时等可恢复故障进入 `Recovering`；SYNCH 恢复成功后回到 `Connected`，失败则转 `Failed`。
- `Fail(reason)` 同时清空 pending 命令、协商参数和会话级缓存（包括 DAQ 运行态/代际、PAG 缓存等）；**`Failed` 下必须先 `Reset()` 才能重新连接**。
- `Disconnecting` 时不应再发新的业务命令；关闭路径应以完成或失败状态结束，避免留下“半连接”。

## 接收线程上的分派

![入站分派：响应唤醒命令等待，EV/SERV 走事件回调，DTO 进测量队列](diagrams/xcp-inbound-dispatch.svg)

图源：[diagrams/xcp-inbound-dispatch.mmd](diagrams/xcp-inbound-dispatch.mmd)

接收线程只做分类和最小必要的交接：

| 入站内容 | 处理 | 后续工作在哪里做 |
| --- | --- | --- |
| 匹配当前命令的 CRM | 在短临界区完成 pending 槽并唤醒等待者 | 调用线程继续解析结果或抛异常 |
| 事件（EV） / 服务请求（SERV） | 归属 `IEventListener` 的回调 | 应用监听器处理；若需改 UI，必须投递到 UI 线程 |
| DTO | `MeasurementSession::OnDto` 复制并入有界队列 | 测量 worker 解码、换算并生成样本帧 |
| 无匹配响应或错误帧 | 按响应分类与当前状态处理；不可恢复则使会话失败 | 由等待命令的路径得到明确错误 |

接收线程不是用户工作线程。尤其不能在 `OnEvent`/`OnDto` 中直接执行阻塞 I/O、等待命令或长时间计算，否则会把底层 socket 接收停住。

## 版本裁决

![版本裁决：CONNECT、探测结果、策略与可信 A2L 证据分别形成协议层/传输层快照](diagrams/xcp-version-resolution.svg)

图源：[diagrams/xcp-version-resolution.mmd](diagrams/xcp-version-resolution.mmd)

- **协议层版本**与**传输层版本**是两份独立结论，不能因为选择 `AsamV15` 就推出协议层主版本，或者反过来。
- `VersionResolver` 综合 CONNECT 响应、`GET_VERSION` 探测、显式策略和可选、可信的 A2L 元数据；每条证据的来源与冲突应有记录。
- 快照只属于当前会话。断连后应清空；重新连到不同版本的对端时，不能沿用旧结论。
- A2L 的版本/对齐提示是**诊断和约束证据**，不是 TCP wire profile 的自动选择器。传输层如何保持这一点见 [02 传输层与 TCP/IP](02-transport-tcp-ip.md)。

## 边界与失败模型

- **响应必须有归属。** 收到一个“看起来像响应”的 Packet 不代表它属于当前调用；解析和匹配失败应走协议错误或会话失败路径，不能把字节当作成功响应。
- **状态失败优先于数据成功。** 处于 `Failed` 后即便又收到迟到的有效字节，也不能秘密恢复为 `Connected`；必须先经过 `Reset()` 重建。
- **错误分层保留。** 传输错误说明通道不可用，超时说明等待上界已到，协议错误说明响应内容不合法，会话状态错误说明此时不允许发命令；上层需要看到不同类别。
- **业务辅助逻辑不污染门面。** 测量规划、A2L 名称解析、标定流程编排位于独立组件或工具层，`XcpMaster` 提供稳定的命令入口和会话事实。

相关专题：[传输层与 TCP/IP](02-transport-tcp-ip.md) · [测量与 DAQ](04-measurement-daq.md) · [xcp_master 工具](05-xcp-master-tool.md)
