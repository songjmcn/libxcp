# 02 传输层与 TCP/IP

[返回索引](README.md) · [传输抽象](diagrams/transport-abstraction.svg) · [TCP 连接](diagrams/tcp-connection-flow.svg) · [TCP 分帧](diagrams/tcp-frame-layout.svg) · [流解码](diagrams/tcp-stream-decoder.svg)

传输层把协议核心的**完整 XCP Packet** 放到 TCP 字节流或 UDP 数据报上。它回答四个问题：连接怎么建立、帧的边界在哪里、帧内容是否可信、收到的字节怎样交给上层。它不决定命令含义，也不根据 A2L 或第一帧“猜”线路格式。

## 统一抽象

![传输抽象：IXcpTransport 的两个实现、IPacketListener 与 CommandExecutor 的关系](diagrams/transport-abstraction.svg)

图源：[diagrams/transport-abstraction.mmd](diagrams/transport-abstraction.mmd)

`IXcpTransport` 只有四件事：`Open(listener)`、`Close()`、`Send(packet)`、`IsOpen()`。`CommandExecutor` 是主要的监听器实现，`TcpTransport` 和 `UdpTransport` 是两种可注入实现；选择由组合根/调用方完成，协议核心不做 `if (tcp)` 分支。

- `Send` 接收的是完整 XCP Packet（不含传输 Header）；实现负责在内部加 Header/CTR，并保证多线程调用安全。
- `Open` 绑定一个 `IPacketListener`；成功后接收线程开始工作，回调包含 Packet、通道关闭、非致命 warning 三类。
- 回调中的 `BytesView` 只在**回调期间**有效；需要跨线程保留时必须复制。
- `Close` 应可重复调用，停止接收后不再回调；等待阻塞调用的线程也要有明确的关闭路径。
- 传输实现是异步的：`OnTransportClosed` 不等于当前业务命令成功，命令层仍需依据超时和会话状态结束等待。

## 选择传输与 Wire Profile

![传输选择：CLI、工程文件、preset、可信 A2L 事实解析为参数，并决定显式还是自动候选试连](diagrams/transport-selection.svg)

图源：[diagrams/transport-selection.mmd](diagrams/transport-selection.mmd)

`ResolvedTransportSelection` 会保留生效参数**以及每项参数的来源**，便于日志、状态页面和问题定位。选择逻辑区分：

| 输入 | 可以决定什么 | 不能决定什么 |
| --- | --- | --- |
| CLI 参数（`--transport`、`--host/port`、`--tcp-profile` 等） | 用户显式的传输类型、端点、Profile、对齐和版本输入 | 不可把不完整输入伪装成“已配置” |
| 工程文件 `connection` 块、`--preset xcplite` | 已持久化的组合或已知互操作组合 | 不能被当作运行时对端事实 |
| **可信** A2L 的 `XCP_ON_TCP_IP` / `XCP_ON_UDP_IP`、对齐和 TL 声明 | 端点、约束、诊断证据；与 CLI 冲突时给出明确说明 | 不能靠 A2L 的 profile hint 自动修改连接内的 Wire Profile；不能据此反推协议层版本 |
| 实际的 XCP 命令/响应 | 协议层版本、能力、会话运行事实 | 不能为了验证 Profile 在同一条连接内切换布局 |

### TCP 的 Profile 为什么必须显式

`AsamV14` 与 `AsamV15` 的 Tail 语义不同。某一种对齐下两者可能碰巧得到相同的总字节数，这并不意味着可以“自动识别”。本实现禁止在已建立的流内探测、试错或中途改变 Profile；一旦发现流已失步，只能关闭连接，重新建立。

唯一的自动形式是**连接级候选试连**：

![TCP 连接流程：每个候选新连接只尝试一次，Accepted 后另起正式连接](diagrams/tcp-connection-flow.svg)

图源：[diagrams/tcp-connection-flow.mmd](diagrams/tcp-connection-flow.mmd)

- `BuildTcpFramingCandidates` 根据已经解析的证据（包括显式请求和可信事实）生成有界、有序候选；候选顺序不是“随便猜”。
- `NegotiateTcpFraming` 为每个候选调用尝试函数；尝试函数必须新建 `TcpTransport`、连接、发送最小验证命令（例如 `GET_STATUS`），然后关闭验证连接。
- 每次尝试归类为 `Accepted`、`Rejected` 或 `Inconclusive`。只有 `Accepted` 才停止扫描；纯超时是 `Inconclusive`，不能当“该 Profile 被拒绝”。
- 返回胜出候选和**全部尝试记录**。正式 `XcpMaster` 使用另一个新连接，不能复用验证连接上的会话。
- 存在历史首成功歧义时，只有显式选择有风险的旧模式才允许继续；普通自动模式对可证明的歧义应拒绝建连，而不是“先用能通的”。这种拒绝比把用户带到错误线路更安全。

## TCP 帧布局

![TCP 帧布局：V1.5 Header + Packet + 可选 Tail；V1.4 Header + Packet](diagrams/tcp-frame-layout.svg)

图源：[diagrams/tcp-frame-layout.mmd](diagrams/tcp-frame-layout.mmd)

### 共同部分

每帧开头是 4 字节 Header：

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0..1 | LEN（uint16，小端） | **只计 XCP Packet 的字节数**，不含 4 字节 Header，也不含 Tail |
| 2..3 | CTR（uint16，小端） | 该方向上的传输计数器；每个连接重新建立基线 |
| 4..4+LEN-1 | XCP Packet | 命令/响应/事件/DTO 等完整协议消息 |

约束：

- `LEN == 0` 非法。`LEN` 超过配置的最大帧/包上限属于畸形，不得靠无限扩容“等一等”。
- `PACKET_ALIGNMENT` 在传输配置中不能是 `Unknown`；TCP 与 UDP 共用对齐含义，但不能从网络字节内容反推。
- 畸形是连接级的错误：已进入“流不可信”状态后不能在同一条连接上继续找下一个 Header。
- 上层收到的 `BytesView` 指向解码器内部稳定缓冲，只在下一次 `Push`、`Finish`、`Reset` 前有效；消费完成前不要再次投喂。

### AsamV15（ASAM Ethernet Transport Layer V1.5）

```text
[LEN u16le][CTR u16le][XCP Packet: LEN bytes][Tail: 0..3 bytes][下一帧 Header]
```

- Tail 是 `PACKET_ALIGNMENT` 要求的 FILL，用于让**下一帧起始偏移**对齐；它位于 LEN 之外。
- Tail 长度由 `(Header 4 + LEN)` 对对齐值取补得到；按常见 8/16/32 bit 对齐，Tail 最多 3 字节。
- **单帧消息可以省略 Tail**。当一帧的 Packet 已完整但暂时没有后续字节时，可以先交帧；如果下一段数据已经到达并开始下一个 Header，而预期 Tail 不完整，则判为畸形。
- 发送侧必须按同一约定填写 Tail。对端若只发单帧并省略 Tail，接收侧要能正确处理，不能误吞下一帧 Header。

### AsamV14（兼容 Profile）

```text
[LEN u16le][CTR u16le][XCP Packet: LEN bytes][下一帧 Header]
```

- 这是以 `XCPliteV1.2` 为互操作基线保留的 Profile；严格按长度读 Packet，**不读取 LEN 之外的 Tail**。
- 兼容实现可能把 DTO/异步 CRM 的消息总长按 4 字节扩长并**计入 LEN**；这是 LEN 内的合法数据，不能与 V1.5 的 LEN 外 Tail 混淆。
- 选择 V1.4 不代表可以忽略 CTR：只是对前向缺号的策略更宽松（见下节），反向或重复仍应视为异常。

## 流解码与状态机

![TCP 流解码器状态机：Header、Payload、帧间填充、畸形终态](diagrams/tcp-stream-decoder.svg)

图源：[diagrams/tcp-stream-decoder.mmd](diagrams/tcp-stream-decoder.mmd)

`TcpStreamDecoder` 是**接收线程独占**的状态机，不是线程安全对象。它面对的是任意分片和粘包：一次 `Push(chunk)` 可以返回 0 到多个完整帧，剩余半帧留在内部缓冲。

状态转换要点：

1. **NeedHeader**：凑齐 4 字节才进入下一步；LEN 合法性在这里就判断。
2. **NeedPayload**：继续判断收到的字节是否够 LEN；不够就等待下一段 `Push`，不能提前交付部分 Packet。
3. **NeedInterFramePadding**：仅 V1.5 可能需要；等待预期的 FILL。已完成但无后续字节的单帧可按“可选 Tail”交付，有下一帧时则必须完整。
4. **Malformed**：LEN 非法/超限、Payload 或 Tail 遇到 EOF 时截断、流中畸形都会进入不可恢复状态；随后调用 `Finish()`/关闭并重建连接，而不是尝试启发式重同步。
5. 每次 `Open` 成功都会重置解码状态和 CTR 基线；**不能用上一条连接的 CTR 校验新连接首帧**。

### CTR 校验策略

- **AsamV15**：严格连续。缺号、重复、后向、方向歧义或看起来不合理的跳变都意味着流不可信，不能继续把后续字节当成有效 Packet。
- **AsamV14**：对前向缺号更宽容，因为 XCPlite 的发送队列可能主动推进全局 CTR 并丢弃了一帧；接收方可以接受并记录 warning/统计。
- **AsamV14 的反向、重复和相差半周（0x8000）的方向歧义**：不能靠猜测继续，应按流异常处理。
- 发送侧的 CTR 分配与写入必须在同一把锁下完成，保证“分配顺序 = 线上的写入顺序”；本地参数校验失败的发送不占用 CTR。
- 采集到的 CTR 对不上时，先看协议层是否给出明确异常/warning；不要为了“继续跑”强行重置 CTR。

## 发送与接收线程模型

![TCP 运行时流水线：发送加 Header/CTR，接收线程解码，回调交给上层](diagrams/tcp-runtime-pipeline.svg)

图源：[diagrams/tcp-runtime-pipeline.mmd](diagrams/tcp-runtime-pipeline.mmd)

- **发送侧**：调用线程经 `Send` 进入；校验、CTR 分配、帧编码和 `send` 有互斥关系，防止两帧交错。发送超时有上界，对端不读导致内核缓冲满时不能永久挂住调用者。
- **接收侧**：由 `TcpTransport` 的内部接收线程驱动；每次最多 `receive_chunk_size` 字节，加入解码器得到完整帧。读到暂时无数据时先有界等待可读事件，再 `recv`，这样 `Close` 可以及时停止线程。
- **完整帧分派**：检查 Profile 对应的 LEN、Tail、CTR 后，把 XCP Packet 交给 `IPacketListener::OnPacketReceived`。`OnTransportWarning` 报告可恢复的计数/策略异常，`OnTransportClosed` 表示通道结束或不可恢复失败。
- **接收回调不做重活**：命令响应的解码/等待唤醒由 `CommandExecutor` 完成；DTO 的入队由 `MeasurementSession` 完成，真正的信封、净荷、时间戳和物理换算在测量 worker 中做。回调必须短，并且不能假设自己在 UI 线程。
- **关闭顺序**：停止并 join 接收线程、关闭 socket、保证后续不再回调、再次关闭幂等。接收线程不得在关闭时仍引用已销毁的监听器或 transport 对象。

### 连接配置（TCP）

`TcpTransportConfig` 与 UDP 配置刻意不同：TCP 是面向连接的，包含：

- **角色**：`Master` 主动连接远端；`Slave` 监听并接受一个入站连接（测试/从机模拟用）。
- **地址与端口**：远端 host/port，本地绑定地址/端口；端口 0 在远端非法，本地端口 0 表示由 OS 分配。
- **连接/接受超时、发送可写等待超时**：都必须大于 0；Timeout 是错误上界，不是静默重试。
- **KeepAlive、SO_REUSEADDR**：按链路需要显式启用；库不擅自替所有连接打开。
- **最大帧/包、receive chunk、重同步上限等**：用于有界缓冲和失败快速判定。
- **Wire Profile 与 PacketAlignment**：都属于连接级冻结配置，不能在一帧失败后“换一种解读再试”。

TCP 本身不提供 XCP 的认证和访问控制；暴露端口、网络隔离与 ECU 侧的权限限制是部署问题，不能由传输层 Header 校验代替。

## UDP 的对照

![UDP 运行时流水线：数据报边界 → 头部解码 → 完整 Packet 分派](diagrams/udp-runtime-pipeline.svg)

图源：[diagrams/udp-runtime-pipeline.mmd](diagrams/udp-runtime-pipeline.mmd)

UDP 与 TCP 共用 `IXcpTransport`/`IPacketListener` 边界，但边界条件不同：

| 方面 | TCP | UDP |
| --- | --- | --- |
| 边界来源 | 字节流中的 LEN/CTR/对齐 Tail；需要重组 | 一个数据报；socket 接收边界明确 |
| 数据可能形态 | 分片、粘包、半帧 | 一个包可包含 0..N 个 Frame；丢包/重复来自网络和协议计数器 |
| 首帧前状态 | 需要连接建立与候选 Profile 验证 | 一般无连接握手；仍要检查端点、版本与配置 |
| 帧解析 | `TcpStreamDecoder::Push` 跨数据块维护状态 | `DecodeUdpDatagram` / `DecodeUdpDatagramAligned` 按数据报解析 |
| 失败粒度 | 流一旦失步，整条连接终止并重建 | 畸形数据报丢弃并报 warning；连接对象可继续 |
| 对端过滤 | 连接建立后由 socket 关联确定 | 可配置严格匹配 `remote_port` 等来源约束 |

UDP 的 `packet_alignment` 用于帧布局和诊断，**不能用于“按字节猜数据报边界”**；数据报边界由 socket 提供。两种传输都把完整 XCP Packet 交给同一协议核心，因此命令、A2L、测量层无需各自写一套 TCP/UDP 分支。

### 与 A2L 的信任边界

A2L 中的 `XCP_ON_TCP_IP`、`XCP_ON_UDP_IP`、版本和对齐信息只能作为**配置输入/诊断证据**。线路 Profile 的选择和连接级试连结果才决定实际线上格式；判断流程见下一专题的 [A2L 与 TCP 线路证据](03-a2l-module.md#a2l-与-tcp-线路证据)。
