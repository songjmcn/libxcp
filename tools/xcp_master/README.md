# XCP Master TUI 工具

`xcp_master` 是一个独立的 C++20 终端 UI 工具，面向 Windows、Linux 与 macOS。它浏览 A2L 数据库，并连接 XCP-on-UDP 或 XCP-on-TCP 从站（Slave）。显示面板与命令输入相互分离；异步轮询 / DAQ 输出会被路由到界面，而不会直接打印在正在输入的内容之上。它不启动也不依赖 XCPlite 的 `cpp_demo`，也不复用 `examples/` 中的源码。完整的平台构建仍依赖与编译器 C++ ABI 匹配的 Boost/A2L 工具链。

> 本文为中文说明；英文原版见 [README_en.md](README_en.md)。

## 构建

```powershell
cmake -S . -B build -DLIBXCP_BUILD_TOOLS=ON -DLIBXCP_BUILD_TESTS=ON
cmake --build build --config Release --target xcp_master
ctest --test-dir build -C Release --output-on-failure
```

用 `-DLIBXCP_BUILD_TOOLS=OFF` 可关闭该工具（默认值）。该选项独立于 `LIBXCP_BUILD_EXAMPLES`，且不会启用 XCPlite。启用工具时，CMake 会通过 FetchContent 拉取固定在某个提交上的 FTXUI v7.0.3；它不是子模块，也不存放在 `thirdparty/` 下。离线构建时，请把 CMake 的标准变量 `FETCHCONTENT_SOURCE_DIR_FTXUI` 设为一份匹配的本地检出。工具目标会把 A2L 桥接运行时库复制到可执行文件旁边。项目自有的 `thirdparty/a2l-sdk` 集成显式链接 Boost.Locale，并用它格式化 A2L 日志时间戳；需提供用同一编译器 ABI 构建的 Boost 包。

启用工具或测试（`LIBXCP_BUILD_TOOLS` / `LIBXCP_BUILD_TESTS` 任一为 ON）时，CMake 还会经 FetchContent 以 URL tarball + SHA256 校验拉取 foxglove/mcap C++ v2.2.0（纯头文件；非 submodule，也不存放在 `thirdparty/`）。同时定义 `MCAP_COMPRESSION_NO_LZ4` 与 `MCAP_COMPRESSION_NO_ZSTD` 后零第三方依赖、录制与转换均不压缩。mcap 只供 `xcp_master` 的 DAQ 录制、`xcp_mcap_export` 转换工具与对应单元测试使用，`libxcp` 主库不链接 mcap。离线构建时，请把 CMake 的标准变量 `FETCHCONTENT_SOURCE_DIR_MCAP` 设为一份本地解压的 mcap 源码目录（需含 `cpp/mcap/include`）。

## 运行

```text
xcp_master (--a2l <path> | -c <file>) [--host <IPv4> --port <1..65535>] [--transport udp|tcp] [--tcp-profile asam-v1.4|asam-v1.5|auto|auto-legacy] [--packet-alignment 8|16|32] [--module <name>] [--mode poll|daq] [--interval-ms <ms>] [--preset xcplite] [--a2l-trusted-snapshot-root <dir>] [--config <file>]
```

必须提供 A2L 文件或工程文件（`-c`/`--config`）之一。两种传输的端点既可以来自命令行选项，也可以来自匹配的 A2L 声明（`XCP_ON_TCP_IP` / `XCP_ON_UDP_IP`）；见[端点推断](#端点推断)。`--module` 过滤符号列表。默认 `--mode poll`，轮询目标间隔为 500 ms。DAQ 模式下不接受 `--interval-ms`，DAQ 时序由 ECU 事件控制。DAQ 的 DTO 布局根据 Slave 上报的能力选择，没有 `--daq-profile` 选项。使用 `--help` 查看当前可用的传输选项。

TCP `auto` 通过真实线路证据确定线路 profile：它先按 A2L 的 TL 版本和 `PACKET_ALIGNMENT` 构造候选列表（二者只影响该列表的*顺序*，从不直接做决定），然后在全新的连接上用真实协议栈逐个验证候选（`VerifyTcpFramingCandidate`）。第一个 `Accepted` 的候选胜出，随后会话会在另一条全新连接上建立；所有验证用连接都会被关闭。每次尝试都会报告为 `被拒`（对端返回了协议违规）、`未决`（完全没有协议级应答——通常是地址/端口不对或 Slave 未启动）或 `接受`。退出码：`0` 已确定；`3` 所有候选都被对端拒绝（需检查布局/对齐）；`4` 至少一个候选仍为未决（检查地址、端口、对端）。`auto-legacy` 显式选择旧的“首个成功即使用”的尝试方式：它可能影响 ECU 会话，且不能确立唯一的 profile。

对于 TCP，工具会先把 A2L 暂存进一个私有快照，再交给 SDK 解析（`--a2l-trusted-snapshot-root`，默认 `<exe dir>/tmp`）；只有当受限的原始文本扫描结果与 SDK 的端点事实一致时，才信任 A2L 的对齐值。快照根目录及其每一级祖先目录都必须只对当前用户（外加 SYSTEM/Administrators）可写；若无法证明这一点（例如某棵树给了 `Users:(F)` 权限），工具会打印 `A2L 受控快照不可信: <reason>` 并继续把 A2L 对齐值视为不可信。此时对 `asam-v1.5` 必须显式指定 `--packet-alignment`。这项保守限制不影响 UDP。

### 端点推断

只给 `--a2l <path>` 时，工具不再强求 `--host`/`--port`。未给出 `--transport` 时，`xcp_master` 会先加载 A2L，基于所有已声明的端点构建嗅探计划并按顺序尝试：先试 TCP 的各分帧候选，再试 UDP。每次尝试都会报告（`试连 TCP 127.0.0.1:5555 AsamV14/8bit：被拒，耗时 41 ms`），第一个产生合法 XCP 应答的候选胜出，之后会话在该传输上建立。退出码与 TCP `auto` 一致：`0` 已连接；`2` 没有任何候选（端点配置不完整，未接触任何端点）；`3` 所有候选都被对端拒绝；`4` 至少一次尝试仍未决。失败摘要只列出实际尝试过的传输，因此 `TCP 候选均未得到合法响应` 绝不意味着尝试过 UDP。

显式意图总是优先于嗅探：

| 输入 | 行为 |
| --- | --- |
| `--a2l x.a2l` | 嗅探：尝试 A2L 声明的所有端点（TCP 先于 UDP）；若命令行给了端点也一并尝试 |
| `--a2l x.a2l --transport tcp` | 只用 TCP。未给 `--tcp-profile` 时等价于 `--tcp-profile auto` |
| `--a2l x.a2l --transport tcp --tcp-profile asam-v1.4` | 使用该 profile，不做嗅探 |
| `--a2l x.a2l --transport udp` | 用 `--host`/`--port` 走 UDP；*不使用* A2L 端点 |
| `--a2l x.a2l --host 1.2.3.4` | 在建立任何连接前拒绝：`--host 与 --port 必须成对出现（只给其中一个无法确定端点）` |
| `-c project.json` | 文件记录了上次实际可用的传输，因此按原样回放，从不嗅探 |

有两处 A2L 层面的限制是刻意保留的。存在多个 `MODULE` 且未指定 `--module` 时，声明会被视为有歧义；`ambiguous` 的 A2L 端点绝不会被当作嗅探证据（`A2L 的 IF_DATA XCP 存在歧义…`）；多个内容不同的实例同样如此——因为选错实例会在没有任何报错的情况下连到另一台 ECU。“不同”按核心对 `SameWireTarget` 使用的同样四要素判定：主机、端口、`PACKET_ALIGNMENT` 与传输层版本——两条声明即使地址一致，但对齐或 TL 版本不同，也属于有歧义。实例数量大于 1、但细节未展开（旧式 A2L）的声明同样按有歧义处理，而不是信任第一条记录。传输类型本身仍然绝不*仅由* A2L 决定——A2L 只决定尝试已声明端点的顺序。

### 工程文件

`-c <file>` / `--config <file>` 加载 JSON 工程文件，免去重新输入 A2L 路径、传输、端点、会话模式与变量列表的麻烦。该文件由交互命令 `save` 写出，因此正常的首次使用流程是：先用显式选项启动，登记需要的变量，然后 `save`。工程文件使用 `schema_version` 1；未知键、类型错误、端口越界、UDP 上出现 `tcp_profile`，以及 `mode` 不是 `poll`/`daq`，都会带行列位置报错，而不是被静默忽略。解析是严格的：JSON 不允许注释，也不允许尾逗号。重复键以最后一个值为准。

```json
{
  "schema_version": 1,
  "a2l_path": "C:/A2L/demo.a2l",
  "connection": {
    "transport": "tcp",
    "host": "127.0.0.1",
    "port": 5555,
    "endpoint_from_a2l": false,
    "tcp_profile": "asam-v1.5",
    "packet_alignment_bits": 8,
    "protocol_version": "1.5",
    "transport_version": "1.5",
    "preset_xcplite": false,
    "a2l_snapshot_root": null
  },
  "session": { "mode": "poll", "interval_ms": 500, "module": "demo" },
  "observe": ["demo::meas_fast"],
  "calibrate": ["demo::cal_gain"]
}
```

`connection` 块记录的是**会话实际运行的值**，而不是命令行里要求的。这一点体现在三处：

- `tcp_profile` 永远是具体的布局（`asam-v1.5` / `asam-v1.4`）。若用 `--tcp-profile auto` 启动，写出的是线路验证所接受的那个候选，绝不会是字面量 `"auto"` —— `auto` 表示“尚未确定”，而保存的文件按定义就是已确定的。
- `packet_alignment_bits` 是胜出候选的对齐值，而不是你输入的数值。
- `protocol_version` / `transport_version` 来自运行期版本快照（`GET_VERSION` / `CONNECT` 的证据），而非 `--protocol-version`。若运行中的会话从未取得某一层的权威证据，该字段会**刻意**写成 `null`：`null` 会让下次加载重新走 CONNECT 协商并重新探测，而写一个占位值会让版本判断建立在错误的前提上。

为了向后兼容，加载时接受 `tcp_profile` 为 `auto` / `auto-legacy` 且同时给出 `packet_alignment_bits` 的文件：此时对齐值会被丢弃（它本来就由胜出候选决定），而不是因为 profile 与对齐值互斥就让整个文件加载失败。

优先级为命令行 > 工程文件 > 内置默认值，逐字段判断。显式的 CLI 传输选项（`--transport`、`--tcp-profile`、`--packet-alignment`、`--preset`）会整体替换 `connection` 块，因为把 CLI 的 `--transport tcp` 与文件里的 `tcp_profile` 混在一起，可能描述出一个从未连接成功过的组合。CLI 的 `--a2l` 与文件中的 `a2l_path` 不一致时报错，而不是静默覆盖。

`save [path]` 在 DAQ 运行期间拒绝执行（保存的端点必须是会话实际使用的那个），且拒绝覆盖已存在的文件；它先写入 `<path>.tmp` 再改名。不带参数时默认路径为 `<exe dir>/<A2L stem>.xcp.json`。加载文件会把 `observe` 符号登记进观测集合、把 `calibrate` 符号登记进标定名单，但不会开始观测：已不存在或不符合准入条件的符号会逐个报名字并跳过，`watch` 仍需手动输入。

`session.config_source` 是 `save` 写出的只读标记，值为 `"runtime"`。加载时接受任意字符串并忽略它：它只是让人能够区分“实际建立过会话后机器写出的快照”和“手改的意图文件”。

### 可复用组件

上述三项决策是库组件，而不是工具私有代码，其他调用方无需包含该工具的 include 路径即可复用：

| 头文件 | 它决定什么 |
| --- | --- |
| `include/libxcp/transport_selection.hpp` | 给定 CLI 意图、A2L 声明与当前连接状态时，应使用哪种传输/协议 profile |
| `include/libxcp/a2l_tcp_alignment.hpp` | A2L 自身的 TCP 端点声明能否作为包对齐（packet alignment）的可靠证据 |
| `include/libxcp/trusted_a2l_snapshot.hpp` | A2L 文件能否被暂存到一个其他身份无法修改的目录 |

它们只依赖 `include/libxcp` 中的其他头文件；`tests/transport_selection_standalone_test.cpp` 仅针对 `include/` 构建，以此保持这一约束。

## 交互命令

- `list [pattern]`：浏览匹配的 A2L 名称，每页 40 条。只查询 A2L 数据库，不读取 ECU 的实时值。输出包含固定事件声明。
- `list all`：在命令结果视图中保留一份可单独完整浏览的快照，包含符合可选模块过滤条件的所有符号（不会被截断到最近的 512 行诊断日志）。执行下一条命令后，该视图恢复为普通结果。
- `more`：显示上一次列表的下一页。
- `info <module::name>`：显示符号的元数据、固定/默认/可用事件列表，以及保守的读写支持状态。
- `remove <module::name>`：把符号从观测集合中移除。在获得焦点的观测目录或观测名单中，可用 F6 添加或移除选中符号（在观测名单中 Del/Backspace 也可移除）。
- `read <module::name>`：单次读取一个标量并换算为物理值。对于一维 MEASUREMENT 数组，可在观测目录或观测名单中展开它，然后激活其“单次读取”动作行；完整向量按每 8 个元素分块读取，并在行内显示。F3 详情从不读取 ECU。
- 轮询模式下，`watch` 立即读取所选符号，之后按目标间隔轮询。变量预览为每个已选符号保留一份带时间戳的最新快照；一维 MEASUREMENT 数组以完整批次发布，可以展开行内检查每个元素。停止会保留快照并标记为已停止。实际周期取决于 ECU 响应时间以及所选符号的数量/大小；这不是硬实时的频率保证。
- DAQ 模式下，`watch` 使用 Slave 事件驱动的 DTO，不套用轮询间隔。F6 接纳“恰好具有一个不同的 A2L `FIXED_EVENT_LIST` 事件，且有匹配的 A2L `EVENT_CHANNEL`”的标量 `MEASUREMENT`；不支持的变量行在被选中之前会显示观测拒绝原因。当已连接的 Slave 上报与 XCPlite 兼容的能力时，F6 还会在静态单 Entry 限制内接纳定长、连续的一维 `MEASUREMENT` 数组。对于结构体的测量叶子（例如 `meas_fast.input` 与 `meas_fast.samples`），INSTANCE 的固定事件会传播到同一模块/实例下嵌套的测量叶子，而不是按名字猜测。`cal.*` 特性仍然不参与 DAQ。一个在 POLL 下可读的 `CHARACTERISTIC/VALUE` 并不自动具备 DAQ 资格。事件 ID 0 是合法的；绝不使用 DEFAULT/AVAILABLE 事件列表来替代。`watch` 会重复静态检查，并仍会校验 ECU 的运行时能力；具备资格不保证 ECU 实际采样。默认布局只支持已验证的、不含时间戳的标准 Absolute-PID 布局、FREE 地址扩展模式和单个 DAQ 列表。XCPlite 兼容路径由 Slave 上报的能力决定，而不是命令行上的厂商开关；它会校验处理器/分辨率/事件等运行时事实，并不意味着支持任意 Slave。数组样本只占用一个 DAQ Entry 和一个 DTO：`watch` 在 `FREE_DAQ` 确认前会检查实际的 Entry 粒度/最大长度、ODT 容量、布局与地址范围。对于生成的 `xcp_slave_demo` A2L，`meas_fast.samples` 与 `meas_slow.history` 各包含 8 个 4 字节元素；展开它们的预览行即可查看每个完整接收到的数组。F6 时的资格判定是静态的，无法保证已连接的 ECU 会接受 DAQ 配置或产生 DTO。不兼容的 DTO 布局会在任何破坏性 DAQ 配置之前报出；布局检查失败时，工具绝不猜测厂商分支。
- 每次 DAQ 配置前，工具会先做本地布局与能力检查。随后它会警告 `FREE_DAQ` 会清空 Slave 的整个动态 DAQ 表，并要求重新输入 `y` 确认。拒绝不会发出任何破坏性配置命令。Stop 后不会恢复 Slave 原有的 DAQ 配置。
- DAQ 运行期间，`read`、`write`、`remove` 会被拒绝；请先停止。DAQ 运行期间观测成员关系被锁定。DAQ 停止后，手动读取与常规的“确认写 + 回读”流程恢复可用。
- `stop` 后回车：停止当前的轮询或 DAQ 会话。轮询会等待任何在途的 XCP 命令返回或超时。
- `write <module::name> <physical-value>`：请求写入一个标量 CHARACTERISTIC/VALUE。工具显示当前值与目标值并要求显式确认，然后写入并回读。
- `find [pattern]`：搜索 A2L 的测量与标定特性；结果分别出现在观测目录（可观测候选）和可标定目录（可写候选）。标量 `CHARACTERISTIC/VALUE` 与经过验证的固定轴 `CHARACTERISTIC/CURVE` 点可能提供写操作；其他候选会显示其策略原因。应用结果时，该命令与预览区的搜索框共享当前的过滤词。搜索只查询 A2L 元数据，不访问 ECU。
- `calmark <module::name>`：把一个符号加入标定名单。登记只记录意图，永不写 ECU。准入规则与 `write` 相同，因此不可写的符号会被拒绝并给出原因。在可标定目录按 F6 可登记或取消登记选中符号（已经处在期望状态时静默处理）；名单通常由界面填充。
- `calunmark <module::name>`：从标定名单中移除一个符号。
- `callist`：显示标定名单及每个符号的写支持状态。
- `save [path]`：写出前面描述的工程文件。
- `record start <path>`：DAQ 采样运行中开始 MCAP 录制（路径原样、不覆盖已存在文件、队满丢最旧帧）；详见下文「MCAP 录制与 Foxglove 转换」。
- `record stop`：停止录制、排空队列并报告写入/丢弃/通道统计。
- `record status`：查看录制状态、路径与已推送帧数。
- `help`、`quit`。

## MCAP 录制与 Foxglove 转换

DAQ 模式下可用 `record` 命令把 event channel 的观测数据（一个 event = 一组 A2L 定义的可观测变量）异步落盘为自描述 `.mcap` 文件。录制由独立线程完成，经有界队列（默认 4096 帧）与 DAQ 解码交接：入队非阻塞、不做磁盘 I/O；**队列满时丢弃最旧帧并计入丢弃统计（有损录制）**，磁盘慢不会阻塞 DAQ 解码。该队列独立于界面预览队列，互不影响。

- `record start <path>`：仅在 `--mode daq` 且 `watch` 已开始采样时可用。路径相对当前工作目录原样使用：不自动建目录、不补扩展名、**拒绝覆盖已存在文件**。重复 start、观测列表为空、任一变量的 A2L 元数据解析失败都会整体拒绝（fail-closed，不允许缺元数据录制）。A2L 原文读取失败或为空时跳过附件并提示。
- `record stop`：停止录制线程、排空队列、写 summary/footer 收尾，并报告统计（写入/丢弃帧数、通道数、写盘错误）。未在录制时仅提示。
- `record status`：报告录制状态、路径与主侧已推送帧数；写入/丢弃/通道统计在 stop 时最终确定。若已因写盘错误自动停止，会提示用 `record stop` 收尾并查看错误。
- `stop`、`disconnect`、`reconnect`、`quit` 都会自动安全收尾进行中的录制（正常写 footer）并报告统计。写盘错误时录制自动停止并截断文件（不写 footer），错误文本经 status/stop 上报。

录制文件内容（每条样本三者全保存）：

- **ECU 内存原始字节(raw) + 换算后物理值 + A2L 内存元数据**。消息体为自定义紧凑二进制编码 `xcp-daq-frame`（布局版本 `xcp-daq-frame/1`，小端）：帧头含 DAQ list/ODT/时间戳/计数器等，逐变量保存标志位、raw 字节、物理值与错误文本；invalid 样本也保留 raw。
- 每个 ODT 一个 channel（首帧惰性注册；从未触发的 ODT 不产生 channel），topic 形如 `event/3/daq/0/odt/1`；Channel.metadata 携带 `event_channel`/`daq_list`/`odt` 及事件名/短名/类型/周期/时间单位/最大 DAQ 列表数等 A2L 事件元数据。
- 每 channel 一个 JSON Schema：`variables[]` 的顺序即解码键序，逐变量记录地址（ECU_ADDRESS 原值，不乘地址粒度）、地址扩展、数据类型、元素宽度、字节序、维度、位掩码、换算方法（含单位）、内存段与物理上下限，可离线重新换算。
- 文件级 `Metadata`（名为 `xcp_master.recording`）记录工具、创建时间、端点、A2L 路径、会话事实（max_dto/地址粒度/字节序/DAQ 处理器与分辨率，查询失败为 null）与观测名单；A2L 原文作为 `Attachment` 一并保存（读取失败则跳过并在 metadata 注明）。
- MCAP profile 为 `xcp`，不压缩，完整 summary/index；消息 logTime/publishTime 为主机接收墙钟（纳秒），XCP 单调时间戳保存在消息体内；sequence 每 channel 独立递增。

录制原件是自定义二进制编码，Foxglove 无法直接解码。用独立转换工具 `xcp_mcap_export`（源码在 `tools/mcap_export/`，随 `LIBXCP_BUILD_TOOLS=ON` 构建）转成 Foxglove 可直接识别的 JSON 编码 MCAP（仅物理值，精简输出）：

```powershell
xcp_mcap_export recording.mcap recording_foxglove.mcap
```

转换输出为扁平 JSON 物理值，Schema 的 `type` 为单一字符串（`number`/`boolean`/`string`/`array`），适配 Foxglove；invalid 输出 `null`，Schema 不声明 `null`。JS Number 只能精确表示绝对值不超过 2^53 的整数。转换工具用法、Foxglove 打开/Plot 路径示例与精度限制见 [tools/mcap_export/README.md](../mcap_export/README.md)。

## 界面布局与键盘

屏幕由四个固定层次组成：两行状态区、主面板、常驻命令输入区，以及一行上下文提示。主面板有六个横向视图：**观测目录**（`观测目录`）、**观测名单**（`观测名单`）、**可标定目录**（`可标定目录`）、**标定名单**（`标定名单`）、**命令结果**（`命令结果`）和**日志**（`日志`）。没有全局的 Watch/Stop/Quit 按钮；命令始终可用，F5 请求停止，F8 切换观测采样的启停（运行中则停止，否则执行 `watch`）。

观测目录搜索 A2L 元数据，始终列出所有可观测候选（测量量与只读特性）；旧的 `全部变量` / `仅采样` 范围标签已取消——采样集合现在位于独立的**观测名单**视图。目录是一份纯概览：每行是 `name | 采 | type`，其中 `采` 标记采样集合成员，`—` 表示未选中（模块名只在状态行以 `MODULE <name>` 显示一次），类型标签使用缩写（`测量 U32`、`特性/VALUE F32`；只有非标量才带形状后缀）。该目录没有实时值列、没有行内展开、没有单次读取。选中一行不会读取 ECU。按 Enter 或 F3 打开仅含元数据的详情：完整符号名、A2L 类别、基础类型、数据形状、元素宽度以及静态能力原因。详情不显示实时样本，也不发出 ECU 请求。F6 切换观测成员关系但不会开始采样；用 F7 进入命令模式并运行 `watch`（或按 F8）即可开始。F4 仅给出提示：标定表单在标定名单中。Esc 关闭当前模态步骤。模态打开期间，后台视图与命令输入无法接收事件。

观测名单只显示加入观测集合的符号（`watch` / F6），不显示其他内容，因此浏览候选与观察实时值是两个分开的屏幕。它是唯一显示实时值、也是唯一可以展开数组的地方：每行带有当前值、采样标记、标定标记和类型。键位：↑/↓ 选择；Enter 展开/收起父行，或在标量/动作行上触发显式单次读取；F3 打开只读详情；F6/Del/Backspace 把符号从观测集合移除（DAQ 运行期间被拒绝——请先停止）；PgUp/PgDn 翻页；F2 切换视图。空名单会显示占位提示，引导回到观测目录（F6 添加）。实时样本会增量刷新名单，不会重建整张表。

可标定目录列出当前 A2L 搜索候选中所有可静态写入的特性（标量 `CHARACTERISTIC/VALUE` 与经过验证的固定轴 `CURVE` 点），也是纯概览：每行是 `name | 已登记 | type`，`—` 表示未登记，没有实时值列。键位：↑/↓ 选择；Enter/F3 打开仅元数据详情（从不写入）；F6 在标定名单中登记或取消登记选中符号（语义同 `calmark`/`calunmark`；不打开表单；标定名单会同步刷新）；F4 仅给出指向标定名单的提示；PgUp/PgDn 翻页；F2 切换视图。打开标定表单后，在显式确认之前绝不写入。

标定名单列出已登记的标定对象（`calmark` / 可标定目录中的 F6），其自身从不发出 ECU 写入。它的行按需重建——进入视图时（用 F2 或点击标签）、符号登记或移除时（可标定目录中的 F6，或 `calmark`/`calunmark`），以及视图可见且有新样本到达时——因此不受 198k 行目录热路径影响。每行显示限定名、A2L 类别、基础类型、数据形状以及最新采样值；已从 A2L 中消失的符号仍会列出并标记 `A2L候选已失效`，以便清理。键位：↑/↓ 选择；Enter/F4 打开标定表单；Del 把符号移出名单；F6 切换观测成员关系；F3 打开只读详情；PgUp/PgDn 翻页；F2 切换视图。`save` 写入工程文件的 `calibrate` 字段的就是这份名单。

UI 以**预览模式**启动，焦点在观测目录列表上。Tab/Shift+Tab 只在搜索框与列表之间循环，无法到达命令输入区。F2 在观测目录、观测名单、可标定目录、标定名单、命令结果和日志之间循环切换，不改变输入模式。顶部视图标签也可以点击：点击某个标签与 F2 等效；进入观测名单、可标定目录或标定名单时，总会从当前状态重建行数据。在观测目录中，Enter 打开只读详情，F6 切换观测成员关系；在可标定目录中，Enter 打开只读详情，F6 切换标定名单登记；两个目录中 F4 都只显示引导提示。在观测名单中，Enter 展开/收起符号或激活显式单次读取行；F3 在所有变量视图中都打开只读详情。F8 全局切换观测采样的启停（运行中停止，否则执行 watch）；F5 请求停止。F7 可从任意视图显式进入**命令模式**：普通字符作为命令文本输入，↑/↓ 浏览命令历史，Enter 提交；成功提交后命令框仍保持激活。Esc 离开命令模式而不提交或清空未完成的草稿，回到之前的变量列表，F7 可重新打开该草稿。单独的 `:`、`m`、`c` 不是操作快捷键；之前的 Ctrl/Command/Alt+A/S 绑定已移除。模态打开时，导航键与 F7 都不会传到后台（F8 也会被吞掉）；Esc 关闭/取消它，F5 取消任何待处理的确认后再请求停止。该 UI 需要交互式终端；低于 80×24 时仍保留命令/状态区域，但会禁用变量详情与危险操作确认。功能键可能被操作系统、终端或笔记本 Fn 设置拦截：请在目标终端中确认 F2–F8 能被正确送达。

写入仍沿用与 `write` 命令相同的保守流程：校验、预读、默认取消的确认、写入、回读。模态确认会显示完整符号以及当前值/目标值（或 `FREE_DAQ` 的后果/profile）。只有 `Y/y` 表示确认；`N/n` 或 Esc 取消，Enter 不算确认，F5 取消并请求停止，其他输入一律吞掉。在命令分发之前已处理的 stop/cancel 会撤销授权；已经发出的 XCP 命令无法撤销。普通命令在另一条命令运行期间不会排队；被拒绝的提交会把文本留在输入框中以便重试，而 `stop` 与 `quit` 享有优先权。搜索结果版本已过期的异步结果会被丢弃，从而保留较新的草稿与当前列表；有效的候选列表更新在模态打开期间会推迟，待其关闭后再生效。结果/日志缓冲区最多保留 512 行；`list all` 使用单独的完整快照。

## 安全与能力边界

A2L 中存在该符号以及 A2L 的 `READ_WRITE` 标志都是元数据，不能证明已连接的 ECU 允许访问。对于未知宽度、位域、超出 32 位 XCP 地址范围的地址、不兼容的地址粒度，或 A2L 与 ECU 字节序不一致的情况，读写都会被保守拒绝。标量写入只支持可逆的 `CHARACTERISTIC/VALUE`；固定轴 `CHARACTERISTIC/CURVE` 的写入只支持经过验证的单个点。两者都需要显式确认，并同时满足 A2L 静态权限与运行时 XCP page 权限。一维 MEASUREMENT 数组可在 POLL 下作为完整快照采样，也可在展开的预览中单次读取；每次读取按 8 个元素分块传输，而 UI 显示整个向量。详情只含元数据，绝不发出 ECU 请求。DAQ 数组仅限于显式选择的 XCPlite 以及经过验证、能放进一个 Entry 和一个 DTO 的定长连续一维 MEASUREMENT；generic profile 下的数组与跨 ODT 拆分的数组仍不支持。数组 DTO 只有在每个元素都转换成功之后才会作为一份完整快照发布；转换失败的样本会保留上一份有效快照并标记为 stale。ECU 侧的保护仍可能拒绝写入；工具不会自行编造或自动执行 Seed&Key 算法。本地命令互斥锁无法阻止 ECU 或另一个 XCP master 在最终权限检查和 WRITE 之间切换 page；写入后的检查能发现某些变化，但无法撤销已经到达另一个 page 的写入。

DAQ 有意不宣称兼容任意 XCP slave。未知/未经验证的 DTO 头、时间戳模式、缺失或有歧义的事件声明、资源不足，或运行时事实不匹配，都会被拒绝，而不是投机性地解码。generic profile 不使用 XCPlite 专有的 DTO 标记、首 ODT 时间戳约定或时间戳单位映射。定长连续一维数组只在显式选择的 XCPlite profile 下、以整 Entry / 整 DTO 路由的方式验证过；不意味着支持 generic 数组或跨 ODT 的数组重组。标定仅支持经过验证的固定轴 CURVE 单点，不支持任意曲线、MAP、结构体、静态 PREDEFINED DAQ、page 切换或自动 ECU 管理。CAN 仍不在本工具支持范围内。

请只连接你有授权的 ECU。手动写入测试请使用非关键的标定值，并遵循 ECU 所有者的恢复流程。自动化测试通过不等于对所有 ECU 的验证；手动 Slave 验证是可选工作，未包含在构建/测试套件中。
