# 04 测量与 DAQ

[返回索引](README.md) · [测量组件](diagrams/measurement-components.svg) · [DTO 流水线](diagrams/measurement-dto-pipeline.svg) · [DAQ 解码组件](diagrams/daq-components.svg)

这一层把“用户想测的变量名”变成“一条 DAQ 配置、一组 DTO 切片和一个物理值样本”。`MeasurementPlanner` 负责规划，`MeasurementSession` 负责运行期编排与解码；A2L 语义通过 `IMeasurementDatabase` 注入，核心不直接读取 A2L 文件。

## 组件与配置过程

![测量组件：规划阶段产生 MeasurementPlan，运行期由 MeasurementSession、XcpMaster、队列与 worker 完成流水线](diagrams/measurement-components.svg)

图源：[diagrams/measurement-components.mmd](diagrams/measurement-components.mmd)

### 主要对象

| 对象 | 职责 | 生命周期/所有权 |
| --- | --- | --- |
| `IMeasurementDatabase` | 按名查找地址、地址扩展、元素数、事件通道等信息；raw → physical | 由调用方实现/适配器持有；`MeasurementSession` 持有非拥有引用 |
| `MeasurementPlanner` | 把变量名和事件通道组织为 DAQ List/ODT 规格及路由，产出 `MeasurementPlan` | 无运行态的长生命周期所有权 |
| `MeasurementPlan` | `DaqListSpec[]` + `MeasurementRoute[]` 的冻结规划 | 交给 `MeasurementSession::Prepare` 使用 |
| `MeasurementSession` | 绑定门面，应用配置、启动/停止，接 `OnDto` 并入队，启 worker，发布样本帧 | 构造时注入数据库；绑定一个生命周期更长的 `XcpMaster` |
| `XcpMaster` | 传输命令和事件出口；DAQ 配置/启停由它发送 | 不拥有 `MeasurementSession`；监听器由调用方注入 |
| `MeasurementCallback` | 消费 `MeasurementFrame` | 在 **worker 线程**执行，不是传输接收线程 |

### 正确的装配顺序

`MeasurementSession` 的典型使用顺序（与头文件注释一致）如下：

```cpp
A2lMeasurementDatabase adapter(db);             // 数据库生命周期长于以下对象
MeasurementSession session(adapter);            // 先构造 session
XcpMaster master(transport, options, &session); // options.event_listener = &session
// ... master.Connect(...) —— session.Bind 需要已连接的 master
session.Bind(master);                           // 不自动订阅事件，必须显式绑定
session.Add("EngineSpeed");
session.Prepare();                              // 规划 + ConfigureDaqListsDynamic
session.Start([](const MeasurementFrame& frame) {
    ConsumeOnWorkerThread(frame);               // 需要 UI 时自行投递回 UI 线程
});
// scope 结束前 Stop()；停止后再释放 master/数据库
```

顺序不能反过来：`Bind` 需要已经连接的门面；`Add`/`Remove`/`Clear` 和影响布局的设置必须在 `Prepare` 前；`Start` 前必须已经 `Prepare`；运行中不能再改会话级布局设置。

### 规划阶段

`MeasurementPlanner::Build` 的输入是变量名列表和数据库，输出是规划：

- 解析名称，取得事件通道、地址、地址扩展、宽度/元素数、转换规则；
- 按事件通道分组，在能力约束下分配到 DAQ List 与 ODT，形成切片偏移与路由；
- 为重叠/不兼容或未知通道产生明确错误，不把没有事件通道的变量随意塞进某个 DAQ List；
- `MeasurementRoute` 把 DTO 的 `(daq_list, odt)`（以及配置代际）映射到变量切片。后续解码只认规划结果，不在每帧到来时重新查 A2L 猜顺序。

## DTO 从网络到物理值

![DTO 流水线：接收线程只入队，worker 解码、物理换算并回调](diagrams/measurement-dto-pipeline.svg)

图源：[diagrams/measurement-dto-pipeline.mmd](diagrams/measurement-dto-pipeline.mmd)

### 入队：接收线程的第一件事

传输接收线程通过 `IEventListener::OnDto` 把 DTO 交给 `MeasurementSession`。此时**只复制必要字节并入有界队列**：

- 队列是互斥/条件变量保护的有界队列，容量为 `kMaxQueue`（256）。队列满时丢弃新 DTO 并累计 `dto_dropped`，不阻塞 socket 接收线程。
- `Dto` 的视图来自传输/解码缓冲，可能在回调返回后失效；入队必须复制。
- 如果传入的数据不属于当前规划（或布局代际已变化），不能按旧路由悄悄解码。

### worker：解码与换算

`MeasurementSession` 的独立 worker 线程取出 DTO 后依次做：

1. **信封解码**：`DtoEnvelopeDecoder` 按 `DtoFrameLayout` 解出 identity、payload 视图、CTR（若启用）和原始时间戳段。识别字段模式（Absolute/RelativeByte/RelativeWord/RelativeWordAligned）、时间戳宽度等来自运行时会话取证或显式设置，不从字节猜。
2. **路由匹配**：按 `daq_list`、`odt` 和当前配置代际找 `MeasurementRoute`；没有路由时不能编造符号名/顺序。
3. **净荷切片**：`DecodePayload(payload, slices)` 按规划中的偏移/宽度取出 `DecodedSlice`（raw bytes、valid）。数组按元素大小分片，不允许截断物理元素。
4. **物理换算**：通过 `IMeasurementDatabase::ToPhysical` / `ToPhysicalElement` 得到 `MeasurementValue`；A2L 适配器负责转换，核心只认窄接口。
5. **组装帧**：形成 `MeasurementFrame` 与其 `MeasurementSample` 列表，然后调用注册的 `MeasurementCallback`。

`MeasurementFrame::sample_count/sample_index` 还支持一个 DTO 携带多个采样（packed）的情况：对每个采样按 stride 取切片，时间戳可能由周期和位置重建，但必须明确标记来源；不能把所有样本都当成同一个瞬时值。

## DAQ 解码组件

![DAQ 解码组件：信封解码、CTR/时间戳、路由、净荷解码、物理换算](diagrams/daq-components.svg)

图源：[diagrams/daq-components.mmd](diagrams/daq-components.mmd)

| 组件 | 负责 | 不负责 |
| --- | --- | --- |
| `DtoFrameLayout` | 识别字段、CTR、时间戳长度/位置、字节序等布局事实 | 不决定 layout 应该是什么 |
| `DtoEnvelopeDecoder` | 从一帧字节按 layout 切出 `DtoEnvelope` | 不查 A2L，不把 raw 转成物理值 |
| `DtoEnvelope` | identity、payload、counter、raw timestamp 的值对象 | 不拥有传输缓冲（视图须尽快消费） |
| `DaqTimestampConverter` | 按显式单位把 raw tick 换为回卷安全的纳秒 | 不知道单位时不得擅自猜；返回 valid=false 并保留 raw |
| `DecodePayload` | 按显式切片得到 `DecodedSlice`（raw/valid） | 不做符号查找、不读取用户数据源 |
| `IMeasurementDatabase` | 符号名 → 物理值转换与元素换算 | 不访问网络、不管理线程、不决定 DAQ 路由 |

## 数据模型与语义

### `MeasurementFrame`

| 字段 | 含义 |
| --- | --- |
| `daq_list` / `odt` | 对应的 DAQ List 与 ODT（ODT 为 0 基） |
| `timestamp` / `timestamp_raw` | 换算后的单调纳秒与原始计数；`timestamp_valid` 为假时前者不能当作有效时间 |
| `timestamp_valid` / `timestamp_source` | 时间是否可用，以及来自 DTO 还是按周期重建（`None`/`Dto`/`Reconstructed`） |
| `counter` | 仅启用了 DTO Counter 且该帧带计数时存在，模 256 的原始值 |
| `counter_lost_before` | 相邻帧之间**观测到**的计数缺口，不等于精确“丢了几个 DTO 原因已证实” |
| `sample_index` / `sample_count` | packed DTO 内第几个采样/总共几个；非 packed 为 0/1 |
| `samples` | 本帧的 `MeasurementSample` 列表 |

### `MeasurementSample`

包含变量名、物理 `value`、复制的 `raw` 字节、`valid`、`error`，以及数组标记与元素列表。**单个样本换算失败时把该样本标为无效并写明 `error`，不要把它伪装成有效旧值，也不要用默认零填充**。数组只有整体换算成功才暴露完整 `elements`，避免半截数组被当成完整结果。

### 计数器、时间戳和统计

- **时间戳**：位宽和单位是两个独立证据；单位未设置（0）时 `timestamp_valid=false`、只保留 `timestamp_raw`。时间戳默认只附在每个采样周期首个 ODT 帧上，其余帧不携带时间戳；非规范从站可显式关闭该假设。
- **计数器**：只有在 DAQ List mode 的 `DTO_CTR` 生效后才有值，且要经回读确认；不能用本地期望代替回读。重复帧、缺口、模 256 值都要按协议计算。
- **统计**（`MeasurementStatistics`）：`dto_received`、`dto_dropped`（队列溢出）、`decode_errors`、`timestamp_wraps`、`counter_gaps`、`counter_lost`。这些数字分别回答不同问题，不能只报一个总丢失量。
- **配置代际**：写入 DAQ 的账本/布局按代际冻结；复位/失败/重连后不能让旧 DTO 命中新配置。

## 失败处理矩阵

| 现象 | 归因与对外表现 | 不能怎么做 |
| --- | --- | --- |
| 接收线程来不及消费 | 队列溢满，`dto_dropped` 增长 | 不能阻塞 socket 收包等待 worker |
| 信封/切片畸形 | 计 `decode_errors`；不发布看似有效的样本 | 不能按“大概位置”硬切 |
| 单个样本换算失败 | `sample.valid=false` + `sample.error`；同帧其他有效样本仍可消费 | 不能把 raw 直接当物理值或返回默认值 |
| 时间戳单位/位宽未知 | `timestamp_valid=false`，保留 `timestamp_raw` | 不能按纳秒解释 raw |
| DTO 计数缺口 | `counter_lost_before`/统计增长；可能与传输/覆盖/迟到有关 | 不能说是“精确丢帧原因”或自动补采样 |
| DAQ 配置下发失败 | `Prepare` 抛错，不运行；账本回滚，必要的未知状态登记 | 不能把本地假设当成从站已接受 |
| session 已停止/故障 | 不再解码或回调，统计保留快照 | 不能继续用悬空 `master`/数据库引用 |

需要标定或写内存的 API 与测量 API 共用命令执行/会话机制，但标定流程（备份、写入、读回、恢复）由内存访问/工具层单独编排，不属于 DTO 解码路径。

相关专题：[A2L 模块](03-a2l-module.md) · [XCP 协议核心](01-xcp-core.md) · [xcp_master 工具](05-xcp-master-tool.md)
