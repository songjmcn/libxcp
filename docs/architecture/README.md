# libxcp 模块架构图

本目录是 `libxcp` 的**代码级架构视图**，回答“谁负责什么、谁依赖谁、一条数据怎样穿过模块”。它不替代 API 参考，也不描述某个具体 ECU 的部署。内容依据当前工作树的公共头文件、实现入口和 CMake 目标整理；后续修改这些边界时，应同步修改图源。

## 阅读顺序

| 文档 | 先看什么 | 适合回答 |
| --- | --- | --- |
| [00 系统总览](00-system-overview.md) | [系统运行视图](diagrams/system-runtime.svg)、[构建目标](diagrams/build-targets.svg) | 这个仓库分几层？核心库和 A2L 为什么隔离？ |
| [01 XCP 协议核心](01-xcp-core.md) | [核心类图](diagrams/xcp-core-classes.svg)、[命令时序](diagrams/xcp-command-sequence.svg)、[会话状态](diagrams/xcp-session-state.svg) | CONNECT、命令串行、响应分派、版本裁决在哪里？ |
| [02 传输层与 TCP/IP](02-transport-tcp-ip.md) | [传输抽象](diagrams/transport-abstraction.svg)、[TCP 连接流程](diagrams/tcp-connection-flow.svg)、[流解码](diagrams/tcp-stream-decoder.svg) | TCP 帧怎样切分？V1.4/V1.5 有什么区别？UDP 有何不同？ |
| [03 A2L 模块](03-a2l-module.md) | [A2L 分层](diagrams/a2l-layers.svg)、[加载时序](diagrams/a2l-load-sequence.svg) | 解析库、桥接层、测量适配器如何分工？ |
| [04 测量与 DAQ](04-measurement-daq.md) | [测量组件](diagrams/measurement-components.svg)、[DTO 流水线](diagrams/measurement-dto-pipeline.svg) | 从变量名到物理值要经过哪些对象和线程？ |
| [05 xcp_master 工具](05-xcp-master-tool.md) | [线程模型](diagrams/tool-runtime-threads.svg)、[命令确认时序](diagrams/tool-command-lifecycle.svg) | TUI 怎样避免阻塞？哪些数据只能在 UI 线程访问？ |
| [06 示例与测试](06-examples-and-tests.md) | [示例/测试关系](diagrams/examples-testing.svg) | 示例和测试各自覆盖哪一层？如何互操作验证？ |

## 图目录

所有图都是“图源 + 生成物”成对保存：`.mmd` 是唯一可手改的源，`.svg` 是 `mmdc` 生成物。链接先列图源，再列可直接浏览的 SVG。

### 系统与构建

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [system-runtime.mmd](diagrams/system-runtime.mmd) | [SVG](diagrams/system-runtime.svg) | 调用方、核心库、A2L 适配、传输实现、平台隔离层 |
| [build-targets.mmd](diagrams/build-targets.mmd) | [SVG](diagrams/build-targets.svg) | CMake 主要目标与依赖方向 |

### XCP 协议核心

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [xcp-core-classes.mmd](diagrams/xcp-core-classes.mmd) | [SVG](diagrams/xcp-core-classes.svg) | 门面、会话、命令执行、内存、版本裁决的类关系 |
| [xcp-command-sequence.mmd](diagrams/xcp-command-sequence.mmd) | [SVG](diagrams/xcp-command-sequence.svg) | 一次命令从入队到响应处理 |
| [xcp-session-state.mmd](diagrams/xcp-session-state.mmd) | [SVG](diagrams/xcp-session-state.svg) | Disconnected / Connecting / Connected / Recovering / Failed |
| [xcp-inbound-dispatch.mmd](diagrams/xcp-inbound-dispatch.mmd) | [SVG](diagrams/xcp-inbound-dispatch.svg) | 接收线程分派响应、事件、DTO |
| [xcp-version-resolution.mmd](diagrams/xcp-version-resolution.mmd) | [SVG](diagrams/xcp-version-resolution.svg) | 协议层与传输层版本分别取证/裁决 |

### 传输层与 TCP/IP

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [transport-abstraction.mmd](diagrams/transport-abstraction.mmd) | [SVG](diagrams/transport-abstraction.svg) | `IXcpTransport`、`IPacketListener` 与两种实现的边界 |
| [transport-selection.mmd](diagrams/transport-selection.mmd) | [SVG](diagrams/transport-selection.svg) | CLI、A2L 事实、Wire Profile 与对端的决策输入 |
| [tcp-connection-flow.mmd](diagrams/tcp-connection-flow.mmd) | [SVG](diagrams/tcp-connection-flow.svg) | Open / 连接 / 接收线程 / 关闭 |
| [tcp-frame-layout.mmd](diagrams/tcp-frame-layout.mmd) | [SVG](diagrams/tcp-frame-layout.svg) | V1.4 与 V1.5 的 Header、Packet、Tail |
| [tcp-stream-decoder.mmd](diagrams/tcp-stream-decoder.mmd) | [SVG](diagrams/tcp-stream-decoder.svg) | 字节流状态机与帧重组 |
| [tcp-runtime-pipeline.mmd](diagrams/tcp-runtime-pipeline.mmd) | [SVG](diagrams/tcp-runtime-pipeline.svg) | socket → 解码 → 分派 → 命令/测量 |
| [udp-runtime-pipeline.mmd](diagrams/udp-runtime-pipeline.mmd) | [SVG](diagrams/udp-runtime-pipeline.svg) | 数据报边界、Header 编解码与分派 |

### A2L

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [a2l-layers.mmd](diagrams/a2l-layers.mmd) | [SVG](diagrams/a2l-layers.svg) | 文件 → 解析库 → 桥接快照 → 核心适配 |
| [a2l-runtime-classes.mmd](diagrams/a2l-runtime-classes.mmd) | [SVG](diagrams/a2l-runtime-classes.svg) | `A2lBridge`、`IA2lDatabase`、`IDaqLayout` 与 `IMeasurementDatabase` |
| [a2l-load-sequence.mmd](diagrams/a2l-load-sequence.mmd) | [SVG](diagrams/a2l-load-sequence.svg) | 加载、发布快照与调用方取得只读视图 |
| [a2l-tcp-trust.mmd](diagrams/a2l-tcp-trust.mmd) | [SVG](diagrams/a2l-tcp-trust.svg) | A2L 传输事实、命令证据与最终 wire profile 的信任边界 |

### 测量与 DAQ

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [measurement-components.mmd](diagrams/measurement-components.mmd) | [SVG](diagrams/measurement-components.svg) | `MeasurementPlanner`、`MeasurementSession`、`XcpMaster` 的关系 |
| [measurement-dto-pipeline.mmd](diagrams/measurement-dto-pipeline.mmd) | [SVG](diagrams/measurement-dto-pipeline.svg) | DTO 入队、解码、换算、发布 |
| [daq-components.mmd](diagrams/daq-components.mmd) | [SVG](diagrams/daq-components.svg) | 信封、净荷、计数器与时间戳解码组件 |

### xcp_master 工具

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [tool-runtime-threads.mmd](diagrams/tool-runtime-threads.mmd) | [SVG](diagrams/tool-runtime-threads.svg) | UI 线程、命令 worker、传输线程、测量 worker、辅助线程 |
| [tool-command-lifecycle.mmd](diagrams/tool-command-lifecycle.mmd) | [SVG](diagrams/tool-command-lifecycle.svg) | 危险命令的确认门、入队、执行、结果回投 |

### 示例与测试

| 图源 | 生成物 | 内容 |
| --- | --- | --- |
| [examples-testing.mmd](diagrams/examples-testing.mmd) | [SVG](diagrams/examples-testing.svg) | 示例、TUI、从站与各层测试的关系 |

## 图例与读图约定

- **实线箭头**表示直接的数据流、所有权或一次实际调用；**虚线箭头**表示“实现/注入/回调/可选边界”。时序图按时间从上到下读，不代表真实毫秒时延。
- **传输层**只负责把完整 XCP Packet 变成 TCP 字节流上的 Frame，或 UDP 数据报上的 Packet；它不解释命令语义。
- **协议核心**不包含 A2L 概念。核心测量接口是 `IMeasurementDatabase`，由独立适配器实现；不要从 `libxcp` 核心反向包含 `libxcp/a2l` 头文件。
- **时间戳、计数器、丢帧统计**是测量会话的元数据，不等同于有效的物理样本。解码失败时不能把旧值伪装成新样本。
- 图里使用的是职责名称（例如“接收线程”），不是新的类名。具体类名和签名以公共头文件为准。

## 维护方式

图源使用 Mermaid 文本格式。仓库不把 `mmdc` 作为运行时依赖；更新图时在开发环境安装 Mermaid CLI，然后从仓库根目录运行：

```bash
mmdc -i docs/architecture/diagrams/<name>.mmd \
  -o docs/architecture/diagrams/<name>.svg \
  --configFile docs/architecture/diagrams/mermaid.config.json \
  --no-font-embed
```

不要手动修改 `.svg`。改图源后重新生成，并同时更新本文档的“图目录”以及对应正文中的文字说明。图中出现类名、线程模型或协议规则变化时，要在同一提交中更新图源和正文，避免“图是旧架构、文字是新实现”。

本组图的制作范围是库、工具、示例与测试的静态结构及关键运行路径。它不穷举所有私有辅助函数，也不把测试替身（fake socket、Python 测试从站）当作生产实现的替代品。
