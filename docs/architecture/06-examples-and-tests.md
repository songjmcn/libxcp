# 06 示例与测试

[返回索引](README.md) · [示例/测试关系](diagrams/examples-testing.svg)

示例负责展示**怎么装配库**，测试负责证明**边界和协议行为**。两者可以互相借用可执行对手端，但不应把示例里的演示逻辑当成库 API，也不应把测试从站当成生产 XCP 服务端。本页按“对象是谁、跑在哪一层、用来证明什么”梳理仓库的示例和测试目标。

## 示例与从站

![示例/测试关系：xcp_master、TCP/UDP 示例、Slave Demo、各类测试与 TSan 的关系](diagrams/examples-testing.svg)

图源：[diagrams/examples-testing.mmd](diagrams/examples-testing.mmd)

| 目标 | 角色 | 覆盖的装配路径 |
| --- | --- | --- |
| `xcp_master` | 交互式 TUI 工具 | `XcpMaster` + 传输选择 + A2L + 测量/标定命令，DAQ 模式可 MCAP 录制，另见 [05 工具](05-xcp-master-tool.md) |
| `xcp_mcap_export` | MCAP 转换工具 | 录制原件（`xcp-daq-frame`）→ Foxglove 可识别 JSON 编码 MCAP |
| `xcp_master_tcp` | TCP 主站命令行示例 | TCP 端点/profile、测量、显式标定写入与回读；可自动拉起或连接外部从站 |
| `xcp_master_udp` / `cpp_demo` | UDP 主站示例与官方示例对手 | UDP 路径；也供 `measurement_demo` 对接 |
| `measurement_demo` | 测量示例 | ECU `UPLOAD` 取 A2L → `A2lBridge` → `A2lMeasurementDatabase` → `MeasurementSession` |
| `xcp_integration_demo` | 综合集成示例 | 测量、标定、CAL 页 API 的组合使用；对接支持对应能力的从站 |
| `xcp_slave_demo` | XCPlite V2.2 从站 | 同时提供 UDP/TCP 对手端；支持 V1.4/V1.5 相关路径和 DAQ |
| `xcp_slave_demo_v12` | XCPlite V1.2 从站 | 旧协议/传输层 1.4 互操作 |
| `xcp_v15_alignment_slave` | 传输层 1.5 对齐从站 | V1.5 对齐候选/互操作测试的受控对手端（测试内部目标） |

主站和从站是**不同进程**。示例在演示时启动一个对端，是为了省去用户手工准备环境；库不内嵌从站，也不会因为加载了某个示例的 A2L 就改变 XCP 协议行为。

## 测试分层

| 目标/测试组 | 使用什么 | 主要验证内容 |
| --- | --- | --- |
| `libxcp_tests` | 进程内 mock/fake transport、固定字节 | 命令编解码、帧格式、会话/回收、错误注入、内存访问、版本裁决、DTO/计数/时间戳、规划与会话单测、A2L 兼容与权限等 |
| `TcpFakeSocketTest`、Socket 平台边界检查 | fake socket + 平台接口检查 | TCP 状态机/错误路径不依赖真实时序；平台系统调用边界没有被核心绕过 |
| `A2lSmoke` / `A2lGolden` / `A2lE2E` / `A2lIsolation` | 生成/金样 A2L、UDP 测试从站、CMake 检查 | 解析与映射；字节级兼容；真实上传/测量路径；核心不反向包含 A2L |
| `XcpliteIntegration`、`XcpliteV12InteropTest`、`XcpV15AlignmentInteropTest` | 本地环回上的真实从站 | 连接/会话与从站的真实互操作，覆盖旧版本与传输层对齐 |
| `XcpMasterWiring` | Python pty + 两个真实从站 | 工具端到端接线：输入事件、连接、观测与断开；键序列/屏幕状态属于独立回归 |
| `XcpMasterMcapRecorderTest` / `XcpMcapExportTest` | MCAP 读写与编解码器 | 录制原件保真、队列淘汰、失败关闭；转换身份保留、物理值往返、单类型 Schema 推断 |
| `sanitize-thread`（ThreadSanitizer） | 同一套核心单测和工具接线可执行目标 | 命令/传输/测量线程共享状态的数据竞争验证；不是新的功能测试层 |

### 为什么有 fake socket 又有真实从站

- **fake/fake socket** 能控制时序、注入超时/断流/半帧/重复/坏参数，验证每个错误分支；它不能证明平台 socket 语义和与真实 ECU 的互操作。
- **真实从站 + 环回**覆盖双端协议、握手、DAQ/上传的端到端路径；它不应被用来精确注入所有坏包，时序也可能受机器负载影响。
- **Python pty 接线测试**覆盖编译后的 TUI 和真实从站，尤其验证“命令在 UI 线程外执行、结果回到 UI”。它依赖终端的伪终端和按键语义，所以应与纯 C++ 协议测试分开看。

测试要遵守：测试通过只说明被测场景在对应平台/对手端下通过，不等于对任意 ECU 的兼容声明；不能用放宽断言/跳过真实失败来长期掩盖协议或线程问题。漏测和失败都应能报告出失败点及原始证据，而不是只给一个最终“未连接”。

## 一次端到端测试怎样穿过各层

以典型的 TCP 测量/标定回归为例：

1. 测试准备 A2L、选择 TCP 端点与 wire profile（必要时通过独立试连候选验证，见 [02 传输层与 TCP/IP](02-transport-tcp-ip.md)）。
2. 主站通过 `TcpTransport` 建立 socket，发送 CONNECT/GET_STATUS 命令；接收线程把 Packet 交给 `XcpMaster` 的协议分派，或把 DTO 交给测量会话。
3. `A2lBridge` 给出数据库，适配器把它接到 `IMeasurementDatabase`；`MeasurementPlanner`/`MeasurementSession` 分配 DAQ、下发配置、启动测量并消费 DTO。
4. 测试断言最终的业务结果（物理值、连接状态、上传字节、UI 状态），同时按需检查中间证据（解码帧、统计、错误码）。不只看单个返回值，也不把测试专属 secret/算法写进生产库。
5. 失败时析构顺序仍要正确：停止测量/连接、等待后台线程和回调退出，再释放数据库/传输；否则一次测试失败会把资源泄漏或竞态掩盖成后续用例异常。

## 测试对象的边界

- **从站是测试工具，不是库的后端。** 生产代码不能依赖 `examples/` 或 `tests/` 目标。
- **A2L 生成器/金样是兼容证据。** 新变化应同时对生成器与独立样本做回归，不能只对“自己生成、自己解析”的闭环。
- **TSan 是并发的补充证据。** 它不验证时序/吞吐，也不能替代 fake socket 对协议错误路径的受控注入；排除竞争后仍要跑功能全量回归。
- **界面测试不等于模型测试。** UI 键序、焦点和模态的回归要和 `MeasurementSession`/`XcpMaster` 的协议单测分开定位，避免用 UI 的偶发等待掩盖真实自动化的协议失败。

相关专题：[系统总览](00-system-overview.md) · [xcp_master 工具](05-xcp-master-tool.md) · [测量与 DAQ](04-measurement-daq.md)
