# libxcp —— XCP Master 协议栈（C++20）

`libxcp` 是一个跨平台（Windows / Linux / macOS）的 **XCP Master 静态库**，
命名空间 `calmcar::xcp`，CMake 目标 `libxcp::libxcp`（产物名 `libxcp.lib` /
`libxcp.a`）。面向汽车 ECU 标定与测量场景，提供从协议编解码、UDP/TCP 传输、
DAQ 数据接收、标定页管理到 A2L 描述文件集成的完整 Master 侧能力，并附带一个
独立终端测量/标定工具 `tools/xcp_master`。

> **版本声明（批次 G 收口 + V1.5 测量标定闭环）**：库版本 **2.0.0**。协议侧
> 工程支持范围为 **XCP PL V1.3 / V1.4 / V1.5**，传输侧为 **XCP on Ethernet
> TL V1.5**（IPv4 UDP 单播 + TCP，含 8/16/32 `PACKET_ALIGNMENT`），并提供
> **TL V1.4**（`AsamV14` TCP 线路布局）用于兼容既有 ECU。版本通过
> `GET_VERSION` 运行时发现，PL/TL 各自独立裁决；探测不可用时进入
> `1.x-conservative` 保守能力集，**不伪造具体 Minor**。
>
> **验证边界**：`asam-v1.5` 线路布局目前由本库自有 loopback、解码器单测与
> 本仓库从站进程覆盖，**尚未与第三方独立实现做互操作验证**；`asam-v1.4` 已与
> XCPlite V1.2 真实进程做过 TCP 互操作 Gate（macOS）。生产使用 `asam-v1.5`
> 前应先与目标 ECU 联调。

## 1. 工程用途

| 能力 | 说明 | 状态 |
|------|------|------|
| XCP 协议核心（PL V1.3～V1.5） | CONNECT/DISCONNECT 会话状态机、CTO 命令编码、RES/ERR/EV/SERV 响应解析、Seed&Key 安全解锁、响应错位防护 | ✅ |
| 版本发现与快照 | Level-1 `GET_VERSION`（`0xC0,0x00`）；PL/TL **独立**快照（reported/effective/source/confidence/capped）、冲突可见、重连重探；`VersionResolver` 可脱离传输层单独裁决 | ✅ 批次 B1 |
| XCP on UDP/IP Transport | 标准 4 字节 Transport Header（LEN/CTR），跨平台 IPv4 Socket，传输层抽象接口 `IXcpTransport`；TL V1.5 `PACKET_ALIGNMENT` 8/16/32 的 Tail 编解码 | ✅ 批次 B2 |
| XCP on TCP Transport | `TcpTransport`（字节流重组、短写处理、不自动重连）；`AsamV15` / `AsamV14` 双线路布局；V1.5 严格 CTR、V1.4 前向 gap 容忍 | ✅ 批次 B-T |
| TCP 线路布局裁决 | `tcp_framing_*`：候选列表、逐候选新建连接试连、`被拒 / 未决 / 接受` 三态裁定；禁止连接内嗅探，允许连接级候选试连 | ✅ |
| 传输选择决策 | `transport_selection.hpp`：由 CLI 意图 + A2L 声明 + 当前连接状态决定 transport / wire profile / 端点 / 对齐，输出可解释的 `ResolvedTransportSelection` | ✅ |
| 内存读写 | `MemoryAccess`：SHORT_UPLOAD 优先、必要时降级 SET_MTA+UPLOAD 分块；写路径含回读校验与 XCP 校验和复算 | ✅ |
| DAQ 基础能力 | 静态/动态 DAQ 落表、ODT 写入、`START/STOP/FREE_DAQ`、账本 `DaqLedger`、配置失败后的未知状态降级 | ✅ |
| DAQ 控制面（V1.5） | `GET_DAQ_LIST_MODE`、`WRITE_DAQ_MULTIPLE`（按 `MAX_CTO` 自动切包）、`DTO_CTR_PROPERTIES`、`GET_DAQ_LIST_INFO`、`READ_DAQ` | ✅ 批次 B0/B2 |
| DAQ 时间关联（V1.5） | `TIME_CORRELATION_PROPERTIES`（查询 + 切换 EV_TIME_SYNC 响应格式）、`GET_DAQ_CLOCK`（legacy/extended）、`UPLOAD_CLOCK_INFO` 原始字节回读、时间戳字节数与分辨率发现 | ✅ 批次 B3 |
| DAQ Packed Mode（V1.5） | `SET/GET_DAQ_PACKED_MODE`（`0xC0,0x01`/`0xC0,0x02`）、按事件/元素打包的测量净荷拆分、运行时 `ReadDaqPackedRuntimeInfo` | ✅ 批次 B4 |
| Dynamic DAQ 测量 | 变量名 → `MeasurementPlanner` 规划 → 动态 DAQ 落表 → DTO 信封/净荷解码 → 时间戳回卷外推 → `MeasurementFrame` 物理值帧回调 | ✅ v1.0 封板 |
| DTO 首 ODT 门控（规范 L2496/L2510/L2534） | 解码器按采样周期首 ODT 限定 CTR/TS（相对模式 ODT 号 0、Absolute 模式 PID==FIRST_PID）；非首 ODT 帧不消费这两段，FILL 字节不误读为计数器；保留非规范 Slave 逃生门 | ✅ 批次18 F1 |
| A2L 集成 | 经唯一 A2L 动态库 `libxcp_a2l`（`libxcp::a2l`，基于上游 a2llib）加载 A2L，变量名解析为地址 / CompuMethod / 事件通道 | ✅ 必编组件 |
| A2L 证据受控化 | `StageTrustedA2lSnapshot`：把 A2L 复制到仅本人可写目录并校验全祖先权限，失败关闭；`ScanA2lTcpCandidate` 受限扫描并与 SDK 双源核对对齐 | ✅ |
| 标定（Calibration） | CAL/PAG 页查询与切换、段信息/页信息、段冻结、`COPY_CAL_PAGE`、`MODIFY_BITS` 位级修改、块 `DOWNLOAD`、写保护与访问权限错误分类 | ✅ 批次 B1 |
| 校验和 | `ComputeXcpChecksum`：`ADD_11/12/14`、`CRC_16`、`CRC_16_CITT`；参数不足的算法返回 `nullopt` 而非猜测 | ✅ |
| 链路预算 | `ComputeLinkBudget`：按 TL V1.5 §7 计算净 XCP 字节与事件预算，未知链路至少判 `Unverified` | ✅ |
| Programming（刷写） | Flash 编程流程 | ⛔ 未实现 |
| CAN / CAN FD Transport | Vector / SocketCAN / Peak 等 | ⛔ 未实现（见 `code-plan/libxcp_measurement_architecture.md` §25/§26） |

**明确不支持（静态能力边界，可经 `XcpMaster::IsCapabilityUnsupported()` 查询）**：

| 能力 | 说明 |
|------|------|
| `Level1OtherSubcommand` | `0xC0` 族只实现了 `GET_VERSION`（`0xC0,0x00`）与 Packed Mode 的 `0xC0,0x01`/`0xC0,0x02`；其余子命令未实现，禁止内容探测式尝试 |
| `Ipv6Transport` | 基础 Profile 只承诺 IPv4 UDP 单播 + IPv4 TCP，不支持 IPv6 |
| `OptionalTlSubcommand` | 四个 Optional TL Subcommand 未实现 |

> `DaqPackedMode` 自批次 B4 起**不再是**静态不支持项：`IsCapabilityUnsupported`
> 返回 `false`，是否真正可用由 `CanUseDaqPackedMode(daq_list, ...)` 依据对端
> 列表/事件属性取证决定，查询结果由 `QueryDaqPackedMode` 回读。

核心数据流：

```text
测量：A2L 变量名 → MeasurementPlanner → Dynamic DAQ 配置 → ECU DTO
      → DtoEnvelopeDecoder（可选 Packed Mode 拆分）→ Timestamp/换算
      → MeasurementFrame 回调

连接：CLI/工程文件/A2L 声明 → ResolveTransportSelection → UDP 或 TCP/线路布局
      →（TCP auto）逐候选试连裁定 → CONNECT → GET_VERSION → PL/TL 双快照

标定：A2L 特性 → 页/段查询 → 换页或 COPY_CAL_PAGE → 写入 → 回读/校验和复算
```

## 2. 代码结构

> 各模块的详细文档见 [docs/modules/ 模块文档索引](#22-模块文档索引)。

```text
libxcp/
├── CMakeLists.txt              # 根构建脚本：核心库 + A2L 栈（必编）+ 可选构建开关
├── CMakePresets.json           # Ninja Release/Debug 预设（含 TOOLS/EXAMPLES/LOG 打开）
├── include/libxcp/             # 公开头文件（API 2.0.0）
│   ├── xcp_master.hpp          #   Master 顶层门面，用户唯一入口
│   ├── session.hpp             #   会话状态机与协商参数管理
│   ├── command_codec.hpp       #   高层参数 → CTO 字节序列编码
│   ├── response_parser.hpp     #   Packet 分类与字段提取
│   ├── command_executor.hpp    #   编码→发送→等响应→超时恢复
│   ├── memory_access.hpp       #   高层内存读写（SHORT_UPLOAD / SET_MTA+UPLOAD）
│   ├── protocol_types.hpp      #   协议常量、强类型别名、基础枚举
│   ├── protocol_version.hpp    #   PL/TL 版本快照、证据来源与置信度
│   ├── version_resolver.hpp    #   PL/TL 独立裁决（可与传输层解耦）
│   ├── transport_selection.hpp #   CLI/A2L → 传输、端点、Profile、对齐决策
│   ├── checksum.hpp            #   XCP 校验和算法（ADD/CRC16/CITT）
│   ├── link_budget.hpp         #   链路负载与事件预算（TL V1.5 §7）
│   ├── trusted_a2l_snapshot.hpp #  受控 A2L 快照暂存与权限校验
│   ├── a2l_tcp_alignment.hpp   #   从 A2L 提取 TCP 候选端点与对齐可信度
│   ├── xcp_error.hpp           #   统一错误分类与异常类型
│   ├── log.hpp                 #   可选日志宏（glog 后端）
│   ├── detail/format_compat.hpp #  std::format / fmt 编译期兼容层
│   ├── ixcp_transport.hpp      #   传输层抽象接口与包监听器
│   ├── udp_transport.hpp       #   标准 XCP on UDP/IP 实现
│   ├── udp_header_codec.hpp    #   4 字节 LEN/CTR Transport Header 编解码
│   ├── udp_transport_config.hpp  #  UDP Transport 配置参数
│   ├── tcp_transport.hpp       #   XCP on TCP 实现（连接/字节流/CTR 策略）
│   ├── tcp_transport_config.hpp  #  TCP Transport 配置参数
│   ├── tcp_wire_profile.hpp    #   AsamV15 / AsamV14 线路布局（必须显式）
│   ├── ethernet_header_codec.hpp # TCP/UDP 通用帧头编解码
│   ├── tcp_stream_decoder.hpp  #   字节流 → XCP 帧重组
│   ├── tcp_framing_candidates.hpp   # 候选生成（A2L 只排序不决定）
│   ├── tcp_framing_negotiation.hpp  # 候选试连与结果模型
│   ├── tcp_framing_verdict.hpp      # 被拒/未决/接受 三态裁定
│   ├── tcp_framing_verification.hpp # 真实协议栈验证与失败分类
│   ├── daq/                    #   DTO 解码子层（A2L-free）
│   │   ├── dto_envelope_types.hpp     # 识别字段模式 / 运行时信封布局
│   │   ├── dto_envelope_decoder.hpp   # 按布局切出 DTO 信封
│   │   ├── dto_payload_decoder.hpp    # ODT 净荷字节级切片解码
│   │   └── daq_timestamp.hpp          # 原始计数 → 单调纳秒，含回卷延展
│   ├── measurement/            #   测量子系统（A2L-free 核心窄接口）
│   │   ├── measurement_database.hpp   # IMeasurementDatabase 窄接口
│   │   ├── measurement_planner.hpp    # 测量规划器
│   │   ├── measurement_session.hpp    # 高级用户 API：DTO 流 → 物理值帧
│   │   ├── measurement_types.hpp      # 核心值类型
│   │   ├── measurement_sample.hpp     # 单样本与帧模型
│   │   └── measurement_result.hpp     # 结果封装类型
│   └── vendor/nlohmann_json/   #   头文件形式 vendored JSON（工程文件解析）
├── src/                        # 核心库实现（与 include 一一对应）
│   ├── daq/                    #   dto_envelope_decoder / dto_payload_decoder / daq_timestamp
│   ├── detail/fs/              #   受控快照文件系统（_win/_posix）
│   ├── detail/socket/          #   平台 Socket 实现（仅 _win/_posix 两份）
│   ├── measurement/            #   measurement_planner / measurement_session / measurement_runtime_profile
│   └── program_logging.*       #   工具/示例/测试的进程级日志初始化辅助
├── thirdparty/                 # 第三方依赖（未经明确指示不得修改）
│   ├── a2llib/                 #   git 子模块：上游 A2L 解析库（MIT）
│   ├── a2l-sdk/                #   A2L 栈构建工程：主树经 add_subdirectory 直接编译（必编）
│   │   ├── a2lbridge/          #     语义适配层 libxcp_a2lbridge（OBJECT，C++20）
│   │   ├── adapter/            #     测量适配器 libxcp_measurement_adapter（OBJECT，核心↔桥接层唯一接触点）
│   │   └── CMakeLists.txt      #     唯一动态库 libxcp_a2l（libxcp::a2l）：桥接+适配+上游 a2l 合成
│   └── XCPlite/                #   git 子模块：Vector 的开源 XCP Slave（测试对手端）
├── tools/                      # 独立工具（LIBXCP_BUILD_TOOLS=ON，不进静态库）
│   ├── xcp_master/             #   A2L 浏览 + UDP/TCP 采样/标定 TUI（FTXUI），DAQ 模式可 MCAP 录制
│   └── mcap_export/            #   录制 MCAP → Foxglove 可识别 JSON 编码 MCAP（xcp_mcap_export）
├── tests/                      # 测试用例（GoogleTest）与测试设施
│   ├── a2l_gen/gen_a2l.py      #   Python 黄金 A2L 生成器（ctest fixture）
│   ├── data/a2l/               #   A2L 测试数据
│   ├── xcp_test_slave/         #   基于 XCPlite 的独立 Slave 进程
│   └── *_test.cpp              #   L1/L2 单元、mock 传输、互操作与工具 CLI 测试
├── examples/                   # 交付用示例程序（不进静态库）
│   ├── xcp_master_udp/         #   Master 连 XCPlite 官方 cpp_demo：CONNECT/A2L/符号读写回读
│   ├── measurement_demo/       #   变量名 → 物理值帧端到端演示（含 RAII 守卫范式）
│   ├── xcp_integration_demo/   #   能力查询/A2L 上传/测量/临时标定/CAL-PAG 集成演示
│   ├── xcp_master_tcp/         #   TCP Master 示例：自动拉起本仓库从站，也可连外部从站/A2L
│   ├── xcp_slave_demo/         #   XCPlite V2.2 UDP/TCP 从站（可生成 A2L）
│   └── xcp_slave_demo_v12/     #   XCPlite V1.2（PL1.2/TL1.4）从站，自带静态库
├── docs/                       # 协议规范、中文速查、模块文档（见 docs/modules/）
├── code-plan/                  # 设计文档与各批次实施记录（markdown）
├── scripts/                    # 代码质量审计与连通性脚本
└── .deps-cache/                # 可选：离线预置的 googletest v1.15.2 源码（存在即使用）
```

### 2.1 分层架构

| 层 | 组成 | 职责 |
|----|------|------|
| 门面层 | `XcpMaster` | 用户唯一入口，持有 Transport 与 Session；DAQ/标定/版本接口 |
| 会话层 | `Session` / `CommandExecutor` | 状态机、单 Pending Command、超时与恢复、响应错位防护 |
| 编解码层 | `CommandCodec` / `ResponseParser` / `ProtocolTypes` / `XcpError` | CTO 编码、RES/ERR/EV/SERV/DTO 解析、错误分类 |
| 版本层 | `protocol_version` / `version_resolver` | PL/TL 独立快照、证据来源、冲突记录、保守降级 |
| 决策层 | `transport_selection` / `tcp_framing_*` | 传输与线路布局选择、候选试连与三态裁定 |
| DAQ 解码层 | `daq/` 四个头文件 | DTO 信封切分、ODT 净荷解码、时间戳换算（A2L-free） |
| 测量层 | `measurement/` | 规划 → DAQ 配置 → 物理值帧回调（A2L-free） |
| 传输层 | `IXcpTransport` → `UdpTransport` / `TcpTransport` | 抽象接口 + 标准 UDP/IP、TCP 实现（预留 CAN 系实现位） |
| 平台层 | `src/detail/socket`、`src/detail/fs` | 平台 Socket 与文件系统能力，各自 _win/_posix 双实现 |
| A2L 组件（必编） | `thirdparty/a2l-sdk`（含 `adapter/`） | A2L 解析、语义适配、`IMeasurementDatabase` 实现 |
| 工具层 | `tools/xcp_master` | 交互式测量/标定前端，复用上述公共组件 |

**依赖隔离**：核心库与测量路径不依赖 A2L——`IMeasurementDatabase` 是核心窄接口，
A2L 接入经唯一动态库 `libxcp_a2l`（`libxcp::a2l`）提供，虽随主工程必编，但隔离由
ctest `A2lIsolation` 门禁持续校验（主树禁引用 A2L 栈 / 桥接与 adapter 公开头禁含
上游 a2llib 与 Boost 头），导出面由 `A2lExportSurface` 门禁持续校验。A2L 栈源码经
`add_subdirectory(thirdparty/a2l-sdk)` 随主工程直接编译，不再消费预构建准备根。

`tools/xcp_master` 与核心库同样保持单向依赖：
`tests/transport_selection_standalone_test.cpp`（ctest 目标
`TransportSelectionStandaloneTest`）只对 `include/` 编译，用来防止决策层偷偷依赖
A2L 栈或工具内部头。

### 2.2 模块文档索引

每个模块的独立文档位于 `docs/modules/`（编写于 v1.0 封板时，若与本文冲突，
以本 README 与 `code-plan/` 最新实施记录为准）：

| 模块文档 | 覆盖内容 |
|----------|----------|
| [代码结构总览](docs/modules/代码结构总览.md) | 顶层目录、分层架构、公开头文件清单、核心数据流 |
| [协议核心](docs/modules/协议核心.md) | 会话状态机、命令编解码、执行器、内存访问、错误模型、顶层门面 |
| [传输层](docs/modules/传输层.md) | `IXcpTransport` 抽象、UDP/IP 实现、LEN/CTR Header、CTR 接收策略 |
| [DAQ 解码](docs/modules/daq解码.md) | DTO 信封/净荷解码、识别字段模式、时间戳回卷延展（A2L-free） |
| [测量子系统](docs/modules/测量子系统.md) | `IMeasurementDatabase` 窄接口、规划器、`MeasurementSession` 帧回调 |
| [A2L 集成](docs/modules/A2L集成.md) | 适配器、桥接层 `a2lbridge`、隔离门禁、构建与测试 |
| [测试](docs/modules/测试.md) | L1-L4 分层、测试文件清单、测试设施、ctest fixture |
| [示例程序](docs/modules/示例程序.md) | `xcp_master_udp`、`measurement_demo` 两轮流程与断言口径 |
| [构建系统](docs/modules/构建系统.md) | CMake 目标、安装规则、构建开关与 Boost 硬依赖、已知构建注意事项 |
| [第三方依赖](docs/modules/第三方依赖.md) | a2llib / a2l-sdk / XCPlite 子模块消费方式与边界纪律 |
| [文档与工程规范](docs/modules/文档与工程规范.md) | `docs/`、`code-plan/`、`scripts/` 与 AGENTS.md 约定 |

### 2.3 平台 Socket 代码的隔离规则

TCP/UDP 传输层已按平台分文件，公共层不再出现任何原生 Socket 类型或 API：

| 位置 | 内容 | 平台 |
|------|------|------|
| `src/detail/socket/socket_ops.hpp` | `SocketOps` 抽象接口 + **纯 POD** 数据类型（`SocketHandle` / `Ipv4Endpoint` / `SocketKind` / `SocketOption`） | 公共 |
| `src/detail/socket/socket_ops_win.cpp` | Winsock 实现（`WSAPoll`、`WinsockGuard` 生命周期、`SOCKET` ↔ `SocketHandle`） | Windows |
| `src/detail/socket/socket_ops_posix.cpp` | POSIX 实现（`poll`、`SO_NOSIGPIPE` / `MSG_NOSIGNAL`） | Linux/macOS |
| `src/detail/socket/event_poller_win.cpp` / `event_poller_posix.cpp` | 等待器实现（各自持有本平台的 Socket 运行库生命周期） | Windows / POSIX |

约定与门禁：

- 公共层（`src/` 下除上述四个文件外的所有源文件与头文件，含公开头 `include/libxcp/`）
  只允许使用 `SocketOps` 的语义接口，**不得**直接调用 `socket`/`bind`/`poll`/`WSAPoll`，
  也不得引入 `winsock2.h`、`sys/socket.h`、`netinet/in.h` 等平台头。
- 新增平台调用时的唯一做法：在 `socket_ops.hpp` 增加语义方法（参数与返回值只含
  上面列出的 POD 类型），在两个平台实现文件里各实现一份；调用方一律走
  `detail::CurrentSocketOps()`。
- 门禁是 ctest 用例 `SocketPlatformBoundary`（`tests/check_socket_platform_boundary.py`），
  它扫描公共层并报告全部违规行；本地可单独运行：
  `ctest -R SocketPlatformBoundary --output-on-failure`。

## 3. 编译方法

### 3.1 环境要求

- CMake ≥ 3.20，C++20 编译器（Windows 默认 VS 2022 生成器，根脚本自动指定）；
  缺少 `std::format` 的编译器（如 GCC 11）会在配置期自动回退到 fmt 11.2
  （默认 FetchContent；`-DLIBXCP_USE_SYSTEM_FMT=ON` 时优先用系统 fmt 11 CONFIG 包，
  离线可用 `FETCHCONTENT_SOURCE_DIR_FMT` 指定源码）
- 跑测试需 GoogleTest：在线 FetchContent 拉取；离线环境预置
  `.deps-cache/googletest/`（自动改用本地源）
- **Boost 为硬依赖**（A2L 栈必编所致）：CONFIG 包，组件 locale / filesystem /
  process；configure 期自动发现（显式 `-DBoost_DIR` > `C:\boost\lib\cmake\Boost-*`
  > `BOOST_ROOT` 环境变量），找不到直接报错并给出指引。本机装有 vcpkg 全局集成时
  其 Boost 缺 locale/process 组件不会被误选（查找已屏蔽环境注入路径），必要时设
  `VCPkgLocalAppDataDisabled=true`
- A2L 专项测试（`A2lSmoke` / `A2lGolden` / `A2lE2E` / `MeasurementAdapterTest` 等）
  另需 Python3
- 构建 `tools/xcp_master` 时由 FetchContent 按固定 git 提交拉取 FTXUI（离线用
  `FETCHCONTENT_SOURCE_DIR_FTXUI`）；该依赖不进 `thirdparty/`
- MCAP 录制/转换依赖 foxglove/mcap C++ v2.2.0（纯头文件），`LIBXCP_BUILD_TOOLS`
  或 `LIBXCP_BUILD_TESTS` 任一开启时由 FetchContent 以 **URL tarball + SHA256**
  拉取，**不是 git 子模块、不入库 `thirdparty/`、不链接进 `libxcp` 主库**；离线
  构建用 `FETCHCONTENT_SOURCE_DIR_MCAP` 指定本地源码（详见
  [tools/mcap_export/README.md](tools/mcap_export/README.md)）

### 3.2 Release 编译（推荐）

A2L 栈（唯一动态库 `libxcp_a2l`，别名 `libxcp::a2l`）随主工程必编，常规配置
无需任何额外开关：

```bash
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release
cmake --build cmake-build-release -j 4
```

也可直接使用预设（`CMakePresets.json`，Ninja）：`cmake --preset "Cmake config(Release)"`、
`cmake --build --preset clangd`、`ctest --preset "ctest(Release)"`。预设默认打开
`LIBXCP_BUILD_TESTS/TOOLS/EXAMPLES/ENABLE_LOG`。

> 注意：Windows（CMake 4.0 + VS 生成器）下 `--build -j N` 偶发在 MSBuild 并行
> 解析项目引用阶段失败于 gtest → ZERO_CHECK（报"0 个错误"但退出码非 0）。
> 遇到时去掉 `-j` 串行构建即可，产物不受影响。
>
> 全新 build 目录的首次构建需编译上游 a2llib 全部翻译单元，耗时数分钟；
> 增量构建不受影响。子模块未初始化（`thirdparty/a2llib/CMakeLists.txt` 缺失）
> 时 configure 会给出明确报错，先执行 `git submodule update --init`。

### 3.3 Debug 编译（仅代码调试用）

```bash
cmake -B cmake-build-debug -S . -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug -j 4
```

### 3.4 安装与清理

```bash
# 安装（release 推荐）
cmake --install cmake-build-release
cmake --install cmake-build-debug

# 清理（完整编译前建议先清理一次）
cmake --build cmake-build-release --target clean
cmake --build cmake-build-debug --target clean
```

安装规则只导出静态库 `libxcp` 与 `include/libxcp` 头树；工具、示例、A2L 运行时
库（`libxcp_a2l`）不随 `--install` 安装（位于构建树的 `thirdparty/a2l-sdk/` 下）。

### 3.5 构建开关

| 开关 | 默认 | 作用 |
|------|------|------|
| `LIBXCP_BUILD_TESTS` | **ON** | GoogleTest 单测/集成测试（ctest 套件） |
| `LIBXCP_BUILD_TOOLS` | OFF | 构建 `tools/`（`xcp_master` TUI + `xcp_mcap_export` 转换工具）；不联动 EXAMPLES / XCPlite |
| `LIBXCP_BUILD_XCPLITE_SLAVE` | OFF | 构建 XCPlite 回环 Slave（L3 集成测试载体） |
| `LIBXCP_BUILD_EXAMPLES` | OFF | 构建 `examples/`；开启时自动跟随打开 `LIBXCP_BUILD_XCPLITE_SLAVE`（无需手工同开两门） |
| `LIBXCP_ENABLE_LOG` | **OFF** | 启用 `LIBXCP_LOG_INFO/WARNING/ERROR`；ON 时要求 C++20 格式化能力与 glog 0.7.1+ |
| `LIBXCP_USE_SYSTEM_FMT` | **OFF** | 仅在需要 fmt 回退时生效：优先使用系统 fmt 11 CONFIG 包，而非固定版本 FetchContent |

A2L 栈（`thirdparty/a2l-sdk` → 唯一动态库 `libxcp_a2l`，别名 `libxcp::a2l`；
桥接层/适配层为并入该库的 OBJECT 目标）为**必编组件**，随主工程无条件构建，
不再提供任何开关。
Boost 自动发现规则：显式 `-DBoost_DIR=<目录>` > Windows 下 `C:\boost\lib\cmake\Boost-*`
取版本最新 > `BOOST_ROOT` 环境变量探测；找不到直接报错并给出指引。如需手工指定
Boost 位置：

```bash
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release `
      -DBoost_DIR=C:/boost/lib/cmake/Boost-1.86.0
```

`thirdparty/a2l-sdk/build-sdk.ps1` 独立 SDK 开发入口已删除，`thirdparty/a2l-sdk`
只作为主树必编子目录。

### 3.6 日志功能

日志默认关闭；关闭时不查找或下载 glog，三个日志宏也不会求值参数。启用方式：

```bash
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release -DLIBXCP_ENABLE_LOG=ON
cmake --build cmake-build-release -j 4
```

启用后要求编译器/标准库支持 C++20 格式化（`std::format` 或 fmt 兼容层）。构建优先
复用 glog 0.7.1+ CONFIG 包；找不到时按固定版本和校验值通过 FetchContent 按需获取，
也可用 `FETCHCONTENT_SOURCE_DIR_GLOG` 指定本地源码目录。`libxcp::libxcp` 会向同一
CMake 构建中的消费者传递启用宏和 glog 链接依赖。

使用日志宏时包含 `libxcp/log.hpp`，格式串使用 `{}`：

```cpp
#include "libxcp/log.hpp"

LIBXCP_LOG_INFO("XCP packet bytes={}", packet_size);
LIBXCP_LOG_WARNING("retry={}", retry_count);
LIBXCP_LOG_ERROR("operation failed: {}", reason);
```

libxcp 核心库不初始化或关闭进程级 glog。启用日志的外部宿主需在工作线程启动前
初始化 glog，并在相关对象/线程销毁后关闭；若要求文件输出而不在终端显示，应在
初始化前设置 `FLAGS_log_dir`、`FLAGS_logtostderr=false`、
`FLAGS_alsologtostderr=false`，并把 `FLAGS_stderrthreshold` 设为高于 ERROR。
本项目自有 tools/examples/tests 已由 `src/program_logging.*` 配置为文件输出，日志
目录相对进程当前工作目录为 `logs/<模块>/<可执行程序名>/`；文件名按级别生成
`<程序名>.<级别>.<时间>.<PID>.glog`，不以点开头，也不创建无 `.glog` 后缀的默认软链接。
普通 CLI、示例结果和 GoogleTest 报告仍使用原有终端输出。

单独链接已安装的静态库时，本项目当前没有导出的 CMake package target；日志开启时
消费方需定义 `LIBXCP_ENABLE_LOG=1` 并自行链接 glog 0.7.1+。运行期间若底层文件系统
写入失败，日志后端自身诊断行为不由 libxcp 保证；核心日志宏会隔离格式化/写日志异常，
不会将日志消息改为另一条业务输出通道。

## 4. 测试

```bash
ctest --test-dir cmake-build-release -C Release --output-on-failure
```

> 建议用 release 版本跑测试；**不要运行 `install/Debug/bin` 下的所有测试**，
> 会导致测试时间大大增加。

测试分层（ctest 名称以实际注册为准）：

- **L1 单元**（`libxcp_tests`）：编解码器、响应解析、DTO 解码、规划器、时间戳、
  错误分类、校验和、链路预算、版本裁决、传输选择、A2L 对齐扫描、受控快照
  （`command_codec_test`、`response_parser_test`、`dto_envelope_decoder_test`、
  `measurement_planner_test`、`daq_timestamp_test`、`checksum_test`、
  `link_budget_test`、`version_resolver_test`、`xcp_master_transport_selection_test`、
  `a2l_tcp_alignment_candidate_test`、`a2l_trusted_snapshot_test`、
  `protocol_types_test` 等）；`TransportSelectionStandaloneTest` 只用 `include/`
  编译，守住决策层不依赖 A2L 栈；
- **L2 mock transport**：`mock_transport.hpp` 模拟链路的会话状态机、恢复与错位防护
  （`session_test`、`recovery_test`、`xcp_master_integration_test`）；V1.5 能力
  用例包括 `get_daq_list_mode_test`、`calibration_block_test`、
  `daq_control_plane_test`、`time_correlation_test`、`daq_packed_mode_test`；
  TCP 用例覆盖帧编解码、流重组、候选裁定与 CTR 策略（`ethernet_header_codec_test`、
  `tcp_stream_decoder_test`、`tcp_transport_test`、`tcp_framing_candidates_test`、
  `tcp_framing_negotiation_test`、`tcp_framing_verification_test`、
  `tcp_framing_auto_interop_test`、`xcp_tcp_loopback_test`）；
- **L3 集成**（需 `LIBXCP_BUILD_XCPLITE_SLAVE=ON`）：真实 UDP/TCP + XCPlite Slave
  子进程回环（`XcpliteIntegration`）；A2L 用例（`xcplite_a2l_read_test`、
  `xcplite_measurement_test`）随本层默认可用（A2L 栈必编）；
  `xcp_v12_interop_test` 对 XCPlite V1.2 真实进程做测量读取/标定写回互操作，
  `xcp_v15_alignment_interop_test` 用独立从站进程验证 8/16/32 对齐，
  `xcplite_tcp_interop_test` 覆盖真实 TCP 对端；
- **示例冒烟**（`LIBXCP_BUILD_EXAMPLES=ON`）：`ExampleXcpMasterUdp`、
  `ExampleMeasurementDemo`、`ExampleCppDemoMeasurement`、
  `ExampleCppDemoCalibration`、`ExampleXcpIntegrationDemo*` 系列；
- **工具 CLI 冒烟**（`LIBXCP_BUILD_TOOLS=ON`）：`XcpMasterTool*` 系列，覆盖
  `--help`、配置文件互斥参数、传输推断与参数拒绝；
- **MCAP 录制与转换**（随 `LIBXCP_BUILD_TESTS=ON` 默认可用，不依赖
  `LIBXCP_BUILD_TOOLS`）：`XcpMasterMcapRecorderTest`（编解码往返、录制读回、
  元数据/附件保真、队列淘汰、失败关闭）与 `XcpMcapExportTest`（Channel 与消息
  身份保留、物理值往返、单类型 Schema 推断、Metadata/Attachment 复制、坏输入
  失败关闭）；
- **A2L 专项**（随 `LIBXCP_BUILD_TESTS=ON` 默认可用）：`A2lSmoke`、`A2lGolden`
  （黄金回归）、`A2lE2E`（端到端）、适配器单测（目标 `MeasurementAdapterTest`）、
  `ParseLargeFileUnderBudget`（性能基线）、`A2lIsolation`（依赖隔离静态门禁）；
- **日志专项**（`LIBXCP_ENABLE_LOG=ON`）：`LibxcpLogFileOutput`、
  `LibxcpLogControlRecovery`、`LibxcpLogUnwritableDirectory`、
  `LibxcpLogDiscoveryNoDirectory`；
- **L4 真 ECU 冒烟清单**见 `code-plan/libxcp_测量子系统_v0.9_记录.md` §6。

## 5. 测量快速上手（变量名 → 帧回调）

```cpp
using namespace calmcar::xcp;
MeasurementSession session(database);          // IMeasurementDatabase（可用 A2L 适配器）
session.Bind(master);                          // XcpMasterOptions.event_listener 挂 &session
session.SetEnvelopeMode(IdentificationFieldType::RelativeWord, 2U);
session.Add("EngineSpeed");                    // 全库唯一名或规范键
session.Prepare();                             // 规划 + 动态 DAQ 落表
session.Start([](const MeasurementFrame& f) {  // 物理值帧回调（worker 线程）
    for (const auto& s : f.samples) { /* s.name / s.value / s.valid */ }
});
// ... 采集期间可查 session.Statistics()（dto_received/dto_dropped/decode_errors/timestamp_wraps）
session.Stop();
```

时间戳语义：按规范 L2534，Slave 只在**每采样周期首个 ODT 帧**传输时钟
（Absolute 识别模式同样适用，规范无例外；XCPlite D13 实然一致）。
该口径为默认值，无需任何调用；分辨率经 `SetTimestampUnit(ns_per_tick)`
注入，回卷由内部 `DaqTimestampConverter` 外推并计入
`Statistics().timestamp_wraps`。仅在对接**每帧都带时间戳的非规范 Slave** 时，
才需在 `Prepare()` 前调用 `session.SetTimestampFirstOdtOnly(false)` 退回旧口径。

#### 5.1 DTO 计数器与时间戳的首 ODT 门控（规范 L2496/L2510/L2534）

解码器（`DtoEnvelopeDecoder`）按规范把 CTR 与时间戳限定在每采样周期首个
ODT 帧，默认开启，无需配置：

| 字段（`DtoFrameLayout`） | 默认 | 含义 | 逃生门 |
|---|---|---|---|
| `counter_first_odt_only` | `true` | CTR 只随首 ODT 帧；非首 ODT 帧的 FILL 字节**不得**读作计数器 | 置 `false` 退回逐帧旧口径 |
| `timestamp_first_odt_only` | `true` | TS 只随首 ODT 帧，Absolute 与相对模式同样适用 | 置 `false` 退回每帧口径 |

首 ODT 的判定依据识别模式：相对模式为 **相对 ODT 号 == 0**；Absolute 模式为
**PID == 该 DAQ 列表的 FIRST_PID**（A2L 桥接层用本帧实际命中的列表取
`FIRST_PID`，不做全局猜测）。

> **`first_odt` 与 `first_pid` 是两个不同职责的字段**（批次18 P1-3 拆分）：
> `DTOFrameLayout::first_odt` 只是 **ODT 号换算基准**
> （`identity.odt = first_odt + 相对号`）；`first_pid` 才是**首 ODT 判定依据**。
> 会话路径两者同值（都来自 START 返回的 FIRST_PID），但直接调用解码器时必须
> 分别设置。`first_pid` 未取证（`nullopt`）时，Absolute 模式按规范默认视为
> **非首 ODT**，CTR/TS 不出现——宁可少解一段，也不把计数器字节当净荷吃掉。

由此产生的调用方可见语义（与 v0.2 不同，属**行为变更**）：

- `MeasurementFrame.counter`：**仅在首 ODT 帧有值**；非首 ODT 帧
  `counter == nullopt`、`counter_lost_before == 0`，不参与缺口统计。
  计数连续性每个采样周期推进一次，delta=1 的连续语义不变。
- 非首 ODT 帧：`raw_timestamp == nullopt`、样本 `timestamp_valid == false`
  （本版本不做时间戳锚点向非首 ODT 传播）。
- 规划器容量预算**不变**：非对齐模式仍为 CTR 预留 1 字节，MAX_DTO 按
  最坏帧（首 ODT）计算。
- 时间戳位宽非整字节等非法布局，**任何帧**（含非首 ODT）都会被拒绝，
  不会在非首 ODT 帧上静默通过。

已知边界：prescaler > 1 时计数器步进未经取证，本版本不做补偿，也不猜测。

#### 5.2 非零 MIN_DAQ 的列表编号

规范的 Dynamic DAQ 在 `ALLOC_DAQ` 里只给 COUNT，列表编号由从站按序分配，
起点是 `GET_DAQ_PROCESSOR_INFO` 的 `MIN_DAQ`（可配置区间为
`[MIN_DAQ, MAX_DAQ-1]`；动态整表下 `MAX_DAQ == MIN_DAQ + n`）。

`Prepare()` 先取证 `MIN_DAQ` 再规划，把它作为编号起点：对手里 MIN_DAQ=2 的
从站，下发的列表号依次是 2、3、…，而不是 0、1、…。取证不可得（从站回
`CMD_UNKNOWN`）时按 0 保守处理，与旧版行为一致。

直接调用 `ConfigureDaqListsDynamic()` 时编号由**调用方**给定，本库不重排
（重排会让调用方手里的编号失效），因此需自行落在
`[MIN_DAQ, MIN_DAQ+n-1]` 内。

Absolute 识别字段下 PID 即绝对 ODT 号，跨列表会重叠、无法从帧内反推归属，
故只放行**单个** DAQ List，且编号须等于 `MIN_DAQ`。

端到端可运行样例：`examples/measurement_demo/measurement_demo.cpp`
（默认启动 examples 内的 cpp_demo → UPLOAD 取 A2L → 适配器 → 会话全链路，含 RAII
守卫范式；无需开启 tests）。覆盖标定与能力查询的完整样例见
`examples/xcp_integration_demo/`。

## 6. 高级协议能力速查

### 6.1 版本快照与保守降级

```cpp
const auto pl = master.GetProtocolVersionSnapshot();   // 协议层
const auto tl = master.GetTransportVersionSnapshot();  // 传输层
for (const auto& conflict : master.VersionConflicts()) {
    // 证据冲突只记录、不改写；是否阻断由调用方决定
}
```

PL 与 TL 从 CONNECT 主版本、`GET_VERSION` 探测、调用方策略与可信 A2L 声明**分别**
裁决；`GET_VERSION` 不可用时不得据此断言"对端是 1.x"。
`VersionResolver::Resolve(inputs)` 可脱离传输层复用。

### 6.2 DAQ 控制面（V1.5）

```cpp
master.SetWriteDaqMultipleEnabled(true);   // ODT Entry 批量写入（按 MAX_CTO 切包）
master.ConfigureDaqListsDynamic(specs);    // FREE_DAQ + ALLOC_DAQ/ODT/ENTRY
const auto mode = master.QueryDaqListMode(daq_list);
const auto ctr  = master.QueryDtoCounterProperties(daq_list);
master.StartDaqSync();                     // START_STOP_SYNCH
```

配置失败时对应列表进入"状态未知"，经 `IsDaqListStateUnknown()` 查询并用
`ClearDaqList()` 重建；`DaqLedger()` 给出每次落表的可审计记录。

### 6.3 DAQ Packed Mode（V1.5）

```cpp
if (master.CanUseDaqPackedMode(daq_list, event_channel)) {
    const auto negotiation = master.SetDaqPackedMode(
        daq_list, DaqPackedMode::ElementGrouped, event_channel,
        DaqPackedTimestampMode::LastSample, sample_count);
    // negotiation.active / negotiation.reason：只有回读确认才算生效
}
```

是否打包由对端列表**与**事件通道属性共同决定，本库不做内容探测；生效后
`ReadDaqPackedRuntimeInfo()` 回读实际 prescaler，测量侧
`MeasurementSession::SetDaqPackedMode()` 按打包方式拆分净荷。

### 6.4 时间关联（V1.5）

```cpp
const auto clock = master.ReadDaqClock();            // GET_DAQ_CLOCK
const auto corr  = master.QueryClockCorrelation();   // TIME_CORRELATION_PROPERTIES
```

`QueryDaqProcessorInfo()` / `QueryDaqResolutionInfo()` 提供时间戳字节数与分辨率
依据；没有证据时不得假定时间戳单位。

### 6.5 标定与校验和

```cpp
master.SetCalPage(CalPageModeBit::kXcp, segment, page);
master.CopyCalPage(request);                 // COPY_CAL_PAGE
master.ModifyBits(address, extension, shift, and_mask, xor_mask);  // 位级修改
master.SetSegmentFreeze(true, segment);      // 段冻结
const auto sum = ComputeXcpChecksum(CalibrationChecksumType::Crc16, bytes);
```

写入路径**不回读**——写成功只表示 Slave 收下了字节，要确认值一致请显式调用
`VerifyMemoryBytes`：它优先用 BUILD_CHECKSUM 让 Slave 算校验和、本地复算比对，
算法参数不足（`ADD_22/24/44`、`CRC_32`、`USER_DEFINED`）时 `ComputeXcpChecksum`
返回 `nullopt`，库不会猜测，改走读回逐字节比较。

#### 标定闭环四态：写响应 → 读回一致 → 活动页生效 → 断电保持

一条成功的写响应只说明 Slave 收下了字节。要断言"标定值已生效且能保持"，
必须逐态取证，**任何一态都不能由前一态推断**：

| 态 | 取证手段 | 不能想当然的地方 |
|---|---|---|
| ① 写入被接受 | `WriteMemoryBytes()` 正常返回 | SHORT_DOWNLOAD / DOWNLOAD 正响应；分块写入**跨块无原子性**（中途失败即前段已写、后段未写），异常消息带已完成量 |
| ② 内存值一致 | `VerifyMemoryBytes(addr, ext, expected)` 返回 `Match` | 优先 BUILD_CHECKSUM + 本地复算，算不出来才退回读回比对。`Indeterminate` 是**没有证据**：既不能当成功，也不该当失配去重写（可能覆盖并发修改） |
| ③ ECU 活动页生效 | `GetCalPage(CalPageAccessMode::Ecu, segment)` 确认活动页（必要时先 `SetCalPage`） | ECU 与 XCP 的读写权限**相互独立**（规范 L1404-1410）：XCP 读得到值，不代表 ECU 正在用这一页 |
| ④ 非易失保存 | `RequestCalibrationStore(timeout)` 观察至 `Completed`，必要时授权台架断电复核 | `Completed` 只表示 Slave 清掉了 `STORE_CAL_REQ`；最终以断电重启后读回为准 |

```cpp
master.WriteMemoryBytes(addr, ext, bytes);                  // ① 写入被接受

const auto verify = master.VerifyMemoryBytes(addr, ext, bytes);  // ② 读回一致
if (verify.status == CalibrationVerificationStatus::Mismatch) { /* 值不对 */ }
else if (verify.status == CalibrationVerificationStatus::Indeterminate) { /* 没证据：重试或上报，别重写 */ }

// ③ 活动页：GetCalPage(CalPageAccessMode::Ecu, segment)->page 是否就是目标页

const auto store = master.RequestCalibrationStore(std::chrono::seconds(2));  // ④ 保存
if (store.status == CalibrationStoreStatus::Pending) { /* 观察期到点仍在写 */ }
else if (store.status == CalibrationStoreStatus::Unknown) { /* 请求可能已生效：禁止盲目重发 */ }
```

要点：

- `SetBlockModeEnabled(true)` 只改变发送形态，**不改变**上述四态；默认关闭，开启后
  仍按 `SLAVE_BLOCK_MODE` / `MAX_BS` 协商，协商不满足自动退回逐块。
- 段冻结只针对**本次保存涉及的段**（`SetSegmentFreeze`，规范 L4346）；冻结不是
  保存，也不是持久化证据。
- 位修改（`ModifyBits`）与复制页（`CopyCalPage`）的响应丢失**不得盲目重放**：
  重放可能把已生效的位再取反一次，或把源页复制两次。丢失后应重新取证当前状态
  再决定，而不是重复提交（口径见 `tests/xcp_master_integration_test.cpp`）。
- `RequestCalibrationStore` 观察期内通信失败返回 `Unknown` 而非抛异常：请求可能
  已经生效。回 `ERR_CMD_UNKNOWN` 则明确 `UnsupportedFeature`（规范没有等效的
  自动持久化后备），不要静默当成功。

### 6.6 传输选择、线路布局与 A2L 证据

`ResolveTransportSelection(request, a2l_facts, &error)` 是纯函数：TCP 必须显式给出
Profile；`AsamV15` 的 alignment 取"CLI > A2L 显式声明"；`AsamV14` 拒绝 16/32；
host/port 必须成对；预设 `xcplite` 原子展开。TCP `auto` 的候选列表由
`BuildTcpFramingCandidates()` 生成，A2L 的 TL 版本与 `PACKET_ALIGNMENT` **只排序、
不决定**，每个候选在全新连接上用真实协议栈验证，首个 `Accepted` 生效。

A2L 文件先经 `StageTrustedA2lSnapshot(source, root)` 落到仅本人可写目录；任一祖先
权限不可证明即失败关闭。`ScanA2lTcpCandidate()` 只解析受限子集，并与 A2L SDK 的
端点事实双源核对，两者不一致时对齐证据判为不可信。

## 7. 独立工具 `xcp_master`（TUI）

`tools/xcp_master` 是独立的 C++20 终端工具（Windows / Linux / macOS），浏览 A2L
并连接 XCP on UDP / TCP 从站；显示区与命令输入分离，异步轮询/DAQ 输出不会打断
输入。启用与用法：

```bash
cmake -B build -S . -DLIBXCP_BUILD_TOOLS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target xcp_master
```

```text
xcp_master (--a2l <path> | -c/--config <file>) [--host <IPv4> --port <1..65535>]
           [--transport udp|tcp] [--tcp-profile asam-v1.4|asam-v1.5|auto|auto-legacy]
           [--packet-alignment 8|16|32] [--module <name>] [--mode poll|daq]
           [--interval-ms <ms>] [--protocol-version 1.2|1.3|1.4|1.5]
           [--transport-version 1.4|1.5] [--preset xcplite]
           [--a2l-trusted-snapshot-root <dir>]
```

要点：

- 只给 `--a2l` 时工具从 A2L 声明构建嗅探计划，TCP 候选优先、其后 UDP，首个产生
  合法 XCP 应答的端点胜出；显式 `--transport` 永远优先于嗅探与 A2L 端点声明；
- `--tcp-profile` 必须显式给出，工具**不**从 A2L 或版本号推断；`asam-v1.5` 目前
  还要求显式 `--packet-alignment`（A2L 的 alignment 未被证明可信时不作配置）；
- TCP `auto` 对每个候选在独立连接上验证并报告 `被拒 / 未决 / 接受`，退出码
  `0` 命中、`3` 全部被对端拒绝、`4` 无协议级应答（需检查地址/端口/对端）；
  `auto-legacy` 逐候选试连保留首个可用结果，不保证唯一性，可能影响 ECU 会话；
- `-c/--config` 加载 `save` 写出的工程文件作为默认值，命令行参数覆盖之；
- `save` 写出 `schema_version` 1 的工程文件（connection / session / observe /
  calibrate），只记录**实际运行值**；未取得权威证据的版本字段写 `null`，
  下次加载重新走 CONNECT 协商；
- 交互命令：`list / more / info / read / watch / stop / write / find / remove /
  calmark / calunmark / callist / save / help / quit`；F2 切视图、F3 详情、
  F6 在观测目录切换观测成员 / 在可标定目录登记标定对象、F8 观测启停、F7 命令模式、
  F5 停止；表单在观测名单 / 标定名单用 Enter 打开；顶部视图标签可直接点击
  （等效 F2），进入观测名单 / 可标定目录 / 标定名单时按需重建行，F6 登记或取消
  登记后标定名单同步刷新；
- 安全性：未知宽度、位域、越界地址、地址粒度不符、A2L/ECU 字节序不一致一律
  拒绝；写操作需显式确认并回读；不自动执行 Seed&Key；DAQ 数组仅限已验证的
  XCPlite 兼容 profile 与单 Entry/单 DTO 固定一维测量。

DAQ 模式下可录制 MCAP：`record start <path>`（DAQ 采样运行时）、`record stop`、
`record status`。录制原件使用自定义二进制编码 `xcp-daq-frame/1`，逐样本保留 ECU
内存原始字节（raw）+ 换算后物理值 + A2L 内存元数据（含 A2L 原文 Attachment）；
Foxglove 不能直接解码该原件，需经独立转换工具 `xcp_mcap_export` 转成 JSON 编码
MCAP 后再打开并绘图。

详细行为、工程文件格式与限制见 [tools/xcp_master/README.md](tools/xcp_master/README.md)（中文说明；英文原版见 [README_en.md](tools/xcp_master/README_en.md)）。MCAP 录制编码布局、元数据与 Schema 规则、转换工具用法与 Foxglove 绘图路径见 [tools/mcap_export/README.md](tools/mcap_export/README.md)。

## 8. 公开头文件

> **API/ABI 说明**：库版本已升至 **2.0.0**，含破坏性变更（`XcpMaster` 构造
> 接口由 `XcpMasterOptions` 替换）。迁移清单见
> [`code-plan/XCP_V1.5_批次B1_实施记录.md`](code-plan/XCP_V1.5_批次B1_实施记录.md)。
> 下列 v1.0 子面（`daq/`、`measurement/`）保持不变。

- **门面与协议核心**：`xcp_master.hpp`、`session.hpp`、`command_codec.hpp`、
  `command_executor.hpp`、`response_parser.hpp`、`memory_access.hpp`、
  `protocol_types.hpp`、`xcp_error.hpp`
- **版本**：`protocol_version.hpp`、`version_resolver.hpp`
- **传输**：`ixcp_transport.hpp`、`udp_transport.hpp`、`udp_header_codec.hpp`、
  `udp_transport_config.hpp`、`tcp_transport.hpp`、`tcp_transport_config.hpp`、
  `tcp_wire_profile.hpp`、`ethernet_header_codec.hpp`、`tcp_stream_decoder.hpp`、
  `tcp_framing_candidates.hpp`、`tcp_framing_negotiation.hpp`、
  `tcp_framing_verdict.hpp`、`tcp_framing_verification.hpp`
- **决策与证据**：`transport_selection.hpp`、`trusted_a2l_snapshot.hpp`、
  `a2l_tcp_alignment.hpp`
- **测量辅助**：`checksum.hpp`、`link_budget.hpp`
- **DAQ 解码**：`include/libxcp/daq/`：`dto_envelope_types.hpp`、
  `dto_envelope_decoder.hpp`、`dto_payload_decoder.hpp`、`daq_timestamp.hpp`
- **测量子系统**：`include/libxcp/measurement/`：`measurement_types.hpp`、
  `measurement_result.hpp`、`measurement_database.hpp`、`measurement_planner.hpp`、
  `measurement_sample.hpp`、`measurement_session.hpp`、`measurement_runtime_profile.hpp`
- **日志与兼容**：`log.hpp`、`detail/format_compat.hpp`
- **A2L 桥接**：`thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/`（`a2l_bridge.hpp`、
  `ia2l_database.hpp`、`a2l_types.hpp`、`compu_method.hpp`、`record_layout.hpp`、
  `daq_layout.hpp`、`if_data_xcp.hpp`、`a2l_export.h` 等；目标 `libxcp::a2l`）
- **A2L 适配**：`thirdparty/a2l-sdk/adapter/include/a2l/`（`a2l_measurement_database.hpp`、
  `event_bound_measurement_database.hpp`）
- **导出宏**：`LIBXCP_A2L_API`（`thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_export.h`）
- **vendored**：`include/vendor/nlohmann_json/`（头文件形式，供工具层解析工程文件，
  公共 API 不暴露其类型）

封板与已知限制记录：`code-plan/libxcp_测量子系统_v1.0_封板记录.md`；
各里程碑实施记录见 `code-plan/libxcp_测量子系统_v0.*_记录.md` 与
`code-plan/B0_*.md` ～ `code-plan/B4_*.md` 与 `code-plan/B-T*_*.md`。

## 9. 文档资源

- `docs/`：XCP 规范与中文速查——PL 基线
  `docs/XCP_1.3.0_document.md`、PL V1.5
  `docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md`（**以同目录原始 PDF 为
  权威准据**，Markdown 转换版存在图文错位）、TL 过渡版
  `docs/ASAM_XCP_Part3_XCP_on_Ethernet_TCP_UDP_1.1.md`（Dev 版，仅作过渡）、
  TL V1.5 正式转换版 `docs/ASAM-AE-MCD-1-XCP-AS-Ethernet-Transport-Layer-V1-5-0.md`、
  **XCP V1.5 Quick Start（标定与测量最小闭环，规范讲解向，TCP/UDP 双承载）
  `docs/XCP_V1.5_QuickStart_标定与测量.md`**、
  `docs/XCPlite_对手端协议调试指南.md`；**模块文档索引见
  [§2.2](#22-模块文档索引)（`docs/modules/`）**
- `code-plan/`：详细设计（`XCP_1.3.0_详细设计_类接口与头文件.md`、
  `libxcp_measurement_architecture.md`、A2L 集成 R4 系列）、各批次实施记录，
  以及 V1.5 工程入口文档——规范符合性裁决与修复方案
  （`XCP_V1.5_规范符合性裁决与修复方案.md`）、总进度与下一步修改计划
  （`XCP_V1.5_总进度与下一步修改计划.md`）、批次 B0–B4（`B0_*.md`～`B4_*.md`）与
  B-T1–B-T5 系列实施记录、发布门与 TSan 收口记录
- 开发规范：`AGENTS.md`（C++20、Doxygen 中文注释、测试与文档要求）；格式：`.clang-format`
