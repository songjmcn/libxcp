# 03 A2L 模块

[返回索引](README.md) · [A2L 分层](diagrams/a2l-layers.svg) · [运行时类图](diagrams/a2l-runtime-classes.svg) · [加载时序](diagrams/a2l-load-sequence.svg) · [TCP 信任边界](diagrams/a2l-tcp-trust.svg)

A2L 是**描述 ECU 测量量、标定量、换算和 DAQ 布局的元数据**。在本仓库中，A2L 不是“另写一套测量实现”：它由 `libxcp_a2l` 唯一动态库内的桥接层（`libxcp_a2lbridge`）冻结为只读快照，再由适配层（`libxcp_measurement_adapter`）接到核心的 `IMeasurementDatabase` 窄接口。这样核心测量模块不用知道 A2L 语法，A2L 解析器也不必直接操控 XCP 传输。

## 分层与依赖方向

![A2L 分层：调用方、核心窄接口与运行时取证、测量适配器与 A2L 桥接（OBJECT 并入 libxcp_a2l）、上游解析器](diagrams/a2l-layers.svg)

图源：[diagrams/a2l-layers.mmd](diagrams/a2l-layers.mmd)

| 层 | 目标/头文件位置 | 职责 |
| --- | --- | --- |
| 上游解析 | 上游 a2llib（静态库，PRIVATE 吞入 `libxcp_a2l`） | 读 A2L 文件，提供原始语义模型和查询能力 |
| 桥接层 | `libxcp_a2lbridge`（OBJECT，并入 `libxcp_a2l`），`libxcp/a2l/*.hpp` | 加载、冻结数据库视图、XCP 信息、DAQ 布局工厂和结构化错误 |
| 测量适配器 | `libxcp_measurement_adapter`（OBJECT，并入 `libxcp_a2l`），`adapter/include/a2l/a2l_measurement_database.hpp` | 把 `IA2lDatabase` 映射成核心的 `IMeasurementDatabase` |
| 核心测量 | `libxcp`，`libxcp/measurement/*.hpp` | 只认 `IMeasurementDatabase`、测量规划和测量会话 |
| 调用方 | `tools/xcp_master`、示例 | 决定加载哪个 A2L、哪些变量参与测量/标定，并展示错误或告警 |

依赖检查有专门的 `A2lIsolation` 测试：核心源码不应出现对 `libxcp/a2l` 的包含；A2L 目标也不应把 XCP 会话策略藏进解析器。新增功能若需要越过这条边界，应优先定义核心侧窄接口，再由适配器实现。

## 运行时对象

![A2L 运行时类图：A2lBridge、IA2lDatabase、IDaqLayout、IfDataXcpInfo、A2lMeasurementDatabase、EventBoundMeasurementDatabase 与核心 MeasurementRuntimeProfile](diagrams/a2l-runtime-classes.svg)

图源：[diagrams/a2l-runtime-classes.mmd](diagrams/a2l-runtime-classes.mmd)

### `A2lBridge`

- `Load(path, options)` 同步加载；`LoadAsync(path, options, ready)` 让解析在 SDK 线程进行，回调通知完成。
- `Database()` 返回 `const IA2lDatabase*`，`XcpInfo()` 返回 `const IfDataXcpInfo*`；**快照发布前或加载失败时为空**，调用方必须先看结果/状态，不能直接解引用。
- `CreateDaqLayout()` 从 A2L 的 PREDEFINED 信息创建静态布局；`CreateDaqLayoutFromLedger(...)` 按本端 WRITE_DAQ 账本冻结布局；还有以 ECU 回读为证据的创建路径。它们是不同的权威来源，不能互相冒充。
- `ListLoadWarnings()` 报告“事实被放弃但没有阻断加载”的情况；告警与失败是两回事，UI/日志必须能显示出来。
- 对象不可拷贝；异步加载的析构要等待 SDK 回调结束。快照发布后允许并发只读。

### `IA2lDatabase`

数据库接口提供按名称查询、搜索、数量、字节宽度、原始值 ↔ 物理值转换等能力。它返回的是**桥接层自己的结果类型**（可带结构化错误），不是核心的 `MeasurementValue`。

`A2lMeasurementDatabase` 是这层到核心的桥：

- 持有一个 **非拥有**的 `const a2l::IA2lDatabase&`；桥/数据库必须比适配器活得久。
- 实现 `IMeasurementDatabase::Find`、`ToPhysical`、`ToPhysicalElement`。
- `Find` 映射地址、地址扩展、元素宽度/元素个数、事件通道等核心所需字段；按名称支持规范键或全库唯一裸名，Found 与 Ambiguous/NotFound 要明确区分。
- 它不重新实现 COMPU_METHOD 或记录布局换算，而是委托桥接层；这样换算规则只有一份。

### DAQ 布局与 XCP 信息

- `IfDataXcpInfo` 是 A2L 中 XCP 相关声明（端点、对齐、版本、DAQ 列表等）的快照；可作配置输入和诊断证据。
- `IDaqLayout` 是“PID/ODT/Entry 到字节切片”的布局契约；A2L 的 PREDEFINED、本端账本、ECU READ_DAQ 回读可能有不同权威级，不能混用。
- 布局按**代际**（generation）冻结；写 DAQ 失败回滚时，本端账本和未知状态要一起处理。核心测量只消费已经冻结的布局，不直接读取 A2L 的 `static_daq_lists` 顺序。

## 加载与发布

![A2L 加载时序：调用 Load，解析后冻结并发布快照，调用方取得只读视图](diagrams/a2l-load-sequence.svg)

图源：[diagrams/a2l-load-sequence.mmd](diagrams/a2l-load-sequence.mmd)

1. 调用方选择本地 A2L 文件（或先通过上传机制取得 A2L 内容），调用 `A2lBridge::Load` / `LoadAsync`。
2. 上游解析器读取文件，桥接层收集加载警告；解析失败返回带阶段信息的 `Result`，不会返回半份“可用”数据库。
3. 桥接层构建冻结数据库视图、`IfDataXcpInfo`、DAQ 布局/换算视图，然后向调用方发布。
4. 调用方在成功之后取得 `Database()`/`XcpInfo()`，创建测量适配器或检查 XCP 信息。**不要提前缓存数据库指针**，也不要在模型仍加载时访问它。
5. 需要解析后的布局时，以显式证据（PREDEFINED/账本/回读）调用对应工厂；没有证据或布局不完整时返回结构化错误，让上层保留 raw DTO 或提示原因。
6. 需要解除加载时，先停止使用数据库和适配器，再销毁桥接对象；异步加载回调未返回前不能销毁桥。

`LoadOptions`、桥接返回值和适配器返回值的具体错误类型分别属于各层，调用方不要靠“空字符串”或异常文本猜测错误种类；使用结构化结果并保留阶段/原因。

## A2L 与 TCP 线路证据

![A2L 与 TCP 信任边界：可信快照、受限扫描、CLI 值与候选顺序；A2L 不能单独决定 wire profile](diagrams/a2l-tcp-trust.svg)

图源：[diagrams/a2l-tcp-trust.mmd](diagrams/a2l-tcp-trust.mmd)

A2L 里可能声明 `XCP_ON_TCP_IP`/`XCP_ON_UDP_IP`、端点、`PACKET_ALIGNMENT` 和传输层版本。这些信息非常有用，但也可能来自旧工程、错误版本或被替换的文件，因此必须区分“文件里写了什么”和“可以据此证明什么”。

- **可信快照**：工具把文件先放到受控的私有快照中，再对其解析/扫描；扫描只读取需要的 IF_DATA/端点/对齐事实，检测是否被替换，避免“检查后又被改”的 TOCTOU。
- **可证明的端点与对齐**才进入 `ResolveTransportSelection` 的输入；不可证明的值按 `Unknown` 丢弃，不用于消除 CLI 歧义。
- **A2L 永远不能单独决定 `TcpWireProfile`**。它也不能通过版本号或 `PACKET_ALIGNMENT` 反推出“协议层就是 1.4/1.5”。最多是给候选排序提供证据或诊断提示。
- **只有新的连接级试连结果**能把候选变成 `Accepted`。验证连接与正式连接分开；在正式连接建立后 Profile 就不再可变。
- 如果 CLI 与 A2L 给出互相矛盾的端点，或无法证明该用哪个，选择层应报告冲突/歧义，而不是“用 A2L 覆盖命令行”或反过来。

## 失败与边界

| 情况 | 对外表现 | 调用方应做什么 |
| --- | --- | --- |
| 文件不存在、语法错误、解析器失败 | `Load` 返回错误（阶段为加载），数据库不可用 | 显示错误，不创建适配器，不配置 DAQ |
| 有告警但模型可用 | 成功 + `ListLoadWarnings()` | 保留并展示告警，不默默省略 |
| 符号找不到/重名 | 适配器的结构化错误 | 让用户消歧，不按“第一个同名符号”继续 |
| 快照未发布 | `Database()/XcpInfo()` 为空 | 等待加载完成并检查状态 |
| 没有 PREDEFINED 布局或证不够 | 创建布局返回错误 | 保留 raw DTO，提示缺少的证据 |
| A2L 中端点/对齐与实际情况不符 | 冲突说明或验证失败 | 让用户修正配置或明确选择候选；不篡改已连接流 |
| 找不到 A2L 中声明的版本 | 诊断/冲突，不阻断或按既有策略处理 | 仍需实测；不把“缺证据”当作“确定版本” |

相关专题：[测量与 DAQ](04-measurement-daq.md) · [传输层与 TCP/IP](02-transport-tcp-ip.md) · [xcp_master 工具](05-xcp-master-tool.md)
