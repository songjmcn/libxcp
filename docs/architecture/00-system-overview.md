# 00 系统总览

[返回索引](README.md) · [系统运行视图](diagrams/system-runtime.svg) · [构建目标](diagrams/build-targets.svg)

libxcp 是一个 **XCP 主站（Master）侧**的 C++20 库。它把“XCP 协议命令/会话”“字节传输”“A2L 语义”“测量与标定”拆成不同边界：协议核心不知道 A2L 文件长什么样，传输实现不知道一条 UPLOAD 命令的含义，A2L 解析器也不直接操作 socket。这样的拆分让 TCP、UDP、A2L 和测量可以分别替换或单独测试。

## 系统运行视图

![系统运行视图：调用方、协议核心、传输层、A2L 适配与平台隔离](diagrams/system-runtime.svg)

图源：[diagrams/system-runtime.mmd](diagrams/system-runtime.mmd)

### 分层职责

| 层 | 主要对象/目录 | 职责 | 不负责 |
| --- | --- | --- | --- |
| 调用方 | `tools/xcp_master`、`examples/`、使用方程序 | 组装配置，驱动连接，选择变量，展示结果 | 不直接解析 TCP Frame 或 XCP 命令响应字节 |
| 公共门面 | `XcpMaster` | 组合传输、命令执行、内存访问、版本、DAQ、测量 | 不把 A2L 解析依赖带入核心 |
| 协议控制 | `Session`、`CommandExecutor`、`CommandCodec`、`ResponseParser` | 单 Outstanding 命令、超时/恢复、状态迁移、编码与响应解析 | 不决定 TCP 帧怎样重组 |
| 能力组件 | `MemoryAccess`、`VersionResolver`、`MeasurementSession` | UPLOAD/DOWNLOAD、版本裁决、变量规划到物理值 | 不拥有传输，不直接解析 A2L 文本 |
| 传输 | `IXcpTransport`、`TcpTransport`、`UdpTransport` | 连接/监听、收发、帧编解码、分派完整 Packet | 不理解命令码、A2L 名称、物理换算 |
| A2L 接入 | 唯一动态库 `libxcp_a2l`（`libxcp::a2l`）：桥接层 + 适配层 | 解析/查询、生成 DAQ 布局、把测量窄接口接到核心 | 核心不链接它；桥接层不操作 XCP 传输 |
| 平台隔离 | `src/detail/socket`、`src/detail/fs` | POSIX / Winsock、文件系统差异 | 不进入协议状态机 |

> 这是代码分层，不是物理部署图。`xcp_master` 可以同时链接核心、A2L 桥接和测量适配器；核心 `libxcp` 不包含 A2L 头文件。仓库的 `A2lIsolation` 测试就是防止这条依赖方向被破坏的边界检查。

## 一次 TCP 测量请求经过哪里

下面按最重要的两条路径说明各层的连接方式。

### 控制路径：发送命令并等待响应

1. 应用或命令 worker 调用 `XcpMaster` 的命令 API，最终由 `CommandExecutor` 编码为 XCP Packet。
2. `CommandExecutor` 通过传输抽象发送；当前会话只允许一个 Outstanding 命令，因此调用方不需要自己做“命令队列 + 响应归属”。
3. `TcpTransport` 把 Packet 封装为 Frame，写入 TCP 字节流；响应由 `TcpStreamDecoder` 从可能粘包/拆包的字节流恢复成帧。
4. 传输接收线程把完整 Packet 回调给 `CommandExecutor`。`Session` 与 `CommandExecutor` 共同保证响应只归属当前命令；超时、SYNCH 恢复或状态失败会清理挂起状态。
5. 业务层收到结果后更新自己的模型。UI 场景下由 `xcp_master` 的 `screen_->Post` 切回 UI 线程。

```text
调用方 → XcpMaster → CommandExecutor/Session → IXcpTransport
                                              ↓ Send
对端 ← TCP 字节流 ← TcpTransport ← TcpStreamDecoder ← TcpTransport 接收线程
                                              ↓ OnPacketReceived / OnEvent / OnDto
                                       CommandExecutor / 业务监听器
```

### 测量路径：从 A2L 变量到物理值

1. `A2lBridge` 加载并发布一份不可变 A2L 快照；`A2lMeasurementDatabase` 实现核心的 `IMeasurementDatabase` 窄接口，提供符号信息与物理换算。
2. `MeasurementPlanner` 根据变量名和 A2L 事件通道生成 `MeasurementPlan`（DAQ List 配置与路由）。
3. `MeasurementSession` 通过 `XcpMaster` 下发 DAQ 配置/启动命令，并在传输接收线程的 `OnDto` 回调中接收 DTO。
4. DTO 入有界队列，由 `MeasurementSession` 的解码 worker 用 `DtoEnvelopeDecoder`、`DecodePayload`、`IMeasurementDatabase` 得到物理样本。队列满时不能阻塞接收线程，丢帧必须计数。
5. 上层收到 `MeasurementFrame`，其中区分有效样本、陈旧样本（stale）、计数器缺口与时间戳信息。

更完整的组件关系见 [04 测量与 DAQ](04-measurement-daq.md)。

## 所有权与生命周期

- **`XcpMaster` 是组合根**。它拥有 `std::unique_ptr<IXcpTransport> m_transport_`、`Session m_session_` 值成员，以及命令执行器、内存访问和 DAQ 相关状态；传输对象由调用方在构造前配置好，注入后由它管理生命周期。
- **`MeasurementSession` 不拥有 `XcpMaster`**。它有一个非拥有引用，使用前要绑定；事件监听器通过 `XcpMasterOptions::event_listener` 注入，不能假设绑定后会自动订阅。
- **A2L 适配器不拥有解析库**。`A2lMeasurementDatabase` 持有 `const a2l::IA2lDatabase&`，`A2lBridge`/数据库必须比适配器活得久。A2L 快照发布后允许并发只读，但加载完成之前不能取数据库视图。
- **回调线程不是 UI 线程**。传输线程、命令 worker、测量解码 worker 都可能触发业务回调；它们不能直接修改 `TuiModel` 等只属于 UI 线程的状态。

## 依赖与构建目标

![构建目标依赖：libxcp_a2l 单动态库（OBJECT 桥接/适配器 + 上游静态吞入）、libxcp 核心与工具](diagrams/build-targets.svg)

图源：[diagrams/build-targets.mmd](diagrams/build-targets.mmd)

主要方向是：

- `libxcp` 是核心静态库，依赖格式化（`libxcp::format`）、线程库和平台 socket/文件适配；可选日志实现不改变协议层的可见行为。
- `libxcp_a2l` 是唯一 A2L 动态库，内部吞入桥接层（`libxcp_a2lbridge`，OBJECT）、适配层（`libxcp_measurement_adapter`，OBJECT）、上游 a2llib 与 Boost；对外提供 `A2lBridge`、数据库快照、DAQ 布局与测量适配器。
- 适配层把 A2L 数据库接到核心的 `IMeasurementDatabase` 窄接口，只 PRIVATE 引核心公开头，不链接核心库。
- `xcp_master`、`xcp_mcap_export`、示例和测试是可执行目标；它们由 CMake 选项按需构建。测试还会额外拉入 GoogleTest。MCAP 录制/转换依赖 `mcap::headers`（FetchContent URL tarball，纯头文件），**只链接进工具与测试，不链接进 `libxcp` 主库**。
- 只有 `libxcp_a2l`（`libxcp::a2l`）在运行时需要与可执行文件放在一起；测试/示例以 POST_BUILD 复制 `$<TARGET_FILE:libxcp::a2l>`。

## 架构边界与判断

1. **传输复用靠 `IXcpTransport`，不是 `if (tcp)` 分叉。** TCP 和 UDP 的配置与帧布局不同，但都向协议层交付完整 XCP Packet；命令层不关心下层是 TCP 流还是 UDP 数据报。
2. **A2L 与核心靠窄接口连接。** 核心只认识 `IMeasurementDatabase`、按名查询和 raw → physical；A2L 的解析细节不渗透到测量会话里。这样核心可被 fake 适配器或非 A2L 数据源驱动测试。
3. **版本和 wire profile 不靠猜。** 协议层版本、传输层版本和 TCP 线路 profile 是不同事实：连接成功后分别取证/裁决；`AsamV14` 与 `AsamV15` 的 Tail 语义不同，不能在一条流上中途切换。
4. **失败要可观察。** 传输错误、会话失败、解码错误、队列丢帧、计数器缺口各有自己的状态和统计，不能合并成“没有新数据”。
5. **UI 是事件的消费者。** 运行线程产生事实，通过任务投递回到 UI 线程形成快照；UI 不直接调用阻塞命令或修改共享模型。

要沿着某个模块继续深入，请按 [README 索引](README.md) 的顺序进入对应专题。
