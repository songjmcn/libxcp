# xcp_master MCAP 录制与 Foxglove 转换 —— 实施记录

状态：实现与 Lead 统一构建/测试验证完成；Foxglove Schema 类型修复后，新增测试 32/32 通过（录制器 18 + 转换 14），全量回归 1580 用例 0 失败。本文按 AGENTS.md 要求记录本次修改内容与测试结果；测试数据取自 Lead build-verify 阶段的实际输出，未做虚构。

- 实施设计（已用户批准）：`code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md`（含附录 B「Lead 实施裁决记录」、附录 C「Foxglove 单一 JSON 类型修复」）。设计 §6.2 第 4 条已由 Lead 终审修订为单一字符串 type 规则（联合数组写法废止），§8 增补类型推断测试条目；修复根因与裁决详见附录 C 及本记录 §6。
- 硬性约束执行情况：C++20；Windows/Linux/macOS；新接口/成员/代码段中文 Doxygen 注释；新文件统一 LF；编辑既有文件保留原行尾（`git diff --numstat` 核对无整文件增删）；未改 thirdparty；mcap 不合入 libxcp 主库（`libxcp` 目标不链接 mcap）；并行实施代理只写代码，构建/测试由 Lead 统一执行。

## 1. 交付概述

1. **录制功能（tools/xcp_master）**：DAQ 模式下 `record start/stop/status` 命令 + 异步录制器，把 event channel 观测数据落盘为自描述 `.mcap`；每条样本同时保存 **ECU 内存原始字节(raw) + 换算后物理值 + A2L 内存元数据**。有界队列（默认 4096 帧）交接，队满丢最旧帧并计数（有损），不阻塞 DAQ 解码。
2. **转换工具（tools/mcap_export，新增独立程序 `xcp_mcap_export`）**：录制 MCAP（自定义二进制编码 `xcp-daq-frame`）→ Foxglove 可直接识别的 JSON 编码 MCAP（`messageEncoding=json`、Schema `encoding=jsonschema`），**输出仅物理值**；invalid 样本输出 null。
3. **MCAP 集成**：CMake FetchContent URL tarball 拉取 foxglove/mcap C++ **v2.2.0**（SHA256 校验；非 submodule、不入库、不入 thirdparty）；`MCAP_COMPRESSION_NO_LZ4` + `MCAP_COMPRESSION_NO_ZSTD` 零第三方依赖、不压缩；离线构建支持 `FETCHCONTENT_SOURCE_DIR_MCAP`。

## 2. 修改内容

### 2.1 新增文件（全部 LF，行数为当前实测 `wc -l`）

| 文件 | 行数 | 内容 |
| --- | --- | --- |
| `tools/xcp_master/xcp_daq_frame_codec.hpp` | 513 | header-only 共享编解码器：`EncodeXcpDaqFrame`/`DecodeXcpDaqFrame`，`xcp-daq-frame/1` 小端布局（设计 §4.3）；解码 fail-closed 不越界读；录制/转换/测试共用 |
| `tools/xcp_master/mcap_recorder.hpp` | 171 | 录制器公开接口（pimpl，不暴露 mcap 头）：`RecordedVariableMeta`、`RecordedEventMeta`（附录 B 第 2 条补齐）、`RecorderDescription`（含 `events`）、`RecorderStats`、`McapRecorder{Open/Push/Stop/Running}` |
| `tools/xcp_master/mcap_recorder.cpp` | 541 | 唯一 `MCAP_IMPLEMENTATION` TU（以 `XCP_MCAP_RECORDER_NO_MCAP_IMPL` 守卫，供测试目标排除）；profile=`xcp`、不压缩、1MiB chunk、完整 summary/index、`enableDataCRC=true`；Metadata(`xcp_master.recording`)+A2L Attachment；每 ODT 惰性注册 channel（topic `event/<ch>/daq/<list>/odt/<odt>`，9 个 metadata 键）；有界队列丢最旧；写盘错误 terminate 截断 |
| `tools/mcap_export/CMakeLists.txt` | 26 | `add_executable(xcp_mcap_export main.cpp mcap_json_convert.cpp)`；链接 `libxcp::libxcp mcap::headers`；MSVC `/utf-8`；`libxcp_configure_program_logging` |
| `tools/mcap_export/mcap_json_convert.hpp` | 44 | 核心转换接口 `bool ConvertXcpMcapToJson(const std::string& input_path, const std::string& output_path, std::string& error)`（不暴露 mcap/nlohmann 类型） |
| `tools/mcap_export/mcap_json_convert.cpp` | 558 | 设计 §6.2 转换规则（第 4 条 type 按 §6 修复）：仅处理 xcp-daq-frame channel；topic/metadata/时间戳/sequence 保留；扁平 JSON 物理值、invalid→null；Metadata/Attachment 原样复制；失败 terminate 截断不产出半截有效文件；成功 stderr 报统计；`InferJsonType` 推断单一 type |
| `tools/mcap_export/main.cpp` | 43 | 薄 CLI：恰好两个位置参数，缺失/多余或失败 → stderr 中文提示 + 退出码 1；成功 0 |
| `tests/xcp_master_mcap_recorder_test.cpp` | 944 | 18 用例：编解码往返全类型、录制回读全保真（含 §4.1 全部 9 个 channel metadata 键断言）、多 event/多 ODT、队列丢帧、生命周期、失败路径、附件与元数据 |
| `tests/xcp_mcap_export_test.cpp` | 1034 | 14 用例：编码/schema/topic/metadata/时间戳保留、物理值一致、invalid→null、Metadata/Attachment 复制、失败路径（不存在/非 MCAP/无 xcp channel/输出已存在/截断与坏消息 fail-closed）、新增 `ConvertTextualJsonSchemaTypes`（STRING/BOOLEAN 大小写、tabverb 优先、缺失回退 number、u64 2^32 不截断） |
| [tools/mcap_export/README.md](tools/mcap_export/README.md) | 67（LF） | 转换工具用法、单类型 Schema 推断规则与 invalid null、Foxglove 打开/Plot 路径示例、JS Number 2^53 精度限制、离线构建 |
| `code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md` | 424 | 已批准设计 + 附录 B Lead 裁决（build-verify 阶段补记）+ 附录 C Foxglove 单一类型修复（Lead 终审修订 §6.2 第 4 条、§8 增补推断测试） |
| `code-plan/xcp_master_MCAP录制与Foxglove转换.md` | 本文 | 修改内容 + 测试结果记录 |

### 2.2 修改文件（保留原行尾，`git diff --numstat` 实测）

| 文件 | 增/删 | 行尾 | 内容 |
| --- | --- | --- | --- |
| `CMakeLists.txt` | 29/0 | LF | `LIBXCP_BUILD_TOOLS OR LIBXCP_BUILD_TESTS` 门控内 FetchContent 声明 mcap v2.2.0（URL + URL_HASH SHA256 + `${LIBXCP_DOWNLOAD_EXTRACT_TIMESTAMP_ARGS}`），`mcap_headers` INTERFACE 库（别名 `mcap::headers`）传播 include 与两个压缩裁剪宏 |
| `tests/CMakeLists.txt` | 52/0 | LF | 新增 `XcpMasterMcapRecorderTest`、`XcpMcapExportTest` 两目标（不依赖 LIBXCP_BUILD_TOOLS）；对编入测试目标的 `mcap_recorder.cpp` 设 `XCP_MCAP_RECORDER_NO_MCAP_IMPL` 源文件属性；两目标 `MCAP_PUBLIC=`（空）中和 Windows dllimport（附录 B 第 1 条） |
| `tools/CMakeLists.txt` | 2/0 | LF | 追加 `add_subdirectory(mcap_export)` |
| `tools/xcp_master/CMakeLists.txt` | 7/2 | CRLF 保留 | 源文件加 `mcap_recorder.cpp`；链接 `mcap::headers`（PRIVATE） |
| `tools/xcp_master/main.cpp` | 460/2 | CRLF 保留 | `record start/stop/status` 命令分发与实现（RecordCommand/RecordStart/RecordStop/RecordStatus/SayRecorderStats/BuildSessionFactsJson）、PrintHelp 录制说明、DAQ 回调锁内取录制器副本后 Push（独立于 UI 队列）、StopWatch/析构自动收尾、成员 `recorder_`/`recorder_mutex_`/`recorder_path_`/`recorder_pushed_`、ConversionToJson/MemorySegmentToJson 元数据序列化 |
| [tools/xcp_master/README.md](tools/xcp_master/README.md) | 30/0 | CRLF 保留 | 构建节补 mcap FetchContent 与 `FETCHCONTENT_SOURCE_DIR_MCAP` 离线说明；交互命令补 record 三条；新增「MCAP 录制与 Foxglove 转换」章节（有损队列、fail-closed、文件格式概要、单类型 Schema、invalid null 与 JS Number 精度、指向转换工具） |
| [tools/xcp_master/README_en.md](tools/xcp_master/README_en.md) | 30/0 | CRLF 保留 | 与中文 README 逐节对应的英文内容（含单类型 Schema、invalid null 与 JS Number 精度） |

### 2.3 关键行为约定（与设计一致）

- `record start <path>` 前置：`--mode daq` 且 DAQ 运行中；路径原样（相对 cwd）、不建目录、不补扩展名、不覆盖已存在文件；重复 start/空观测列表/任一变量元数据解析失败 → 整体拒绝（fail-closed）；A2L 读失败跳过附件并提示。
- `stop`/`disconnect`/`reconnect`/`quit` 自动安全收尾（排空队列、写 summary/footer）；写盘错误自动停止并 terminate 截断（不写 footer），错误经 status/stop 上报。
- 录制消息 logTime/publishTime = Push 时刻主机墙钟 ns；XCP 单调时间戳在消息体内；sequence 每 channel 独立递增。
- 转换输出仅物理值：标量 number/bool/string、数组 JSON 数组、invalid→null（Schema 不声明 null）；输出 Schema 的每个属性与数组 `items.type` 均为单一字符串，按 A2L 元数据推断（详见 §6）；不输出 raw/error/帧头；变量名为规范名 `module::name`（Plot 路径按 `.` 分隔，`::` 不受影响）。
- Foxglove Plot 消息路径示例：`/event/3/daq/0/odt/1.demo::meas_fast`；JS Number 精度 ±2^53，超大 int64/uint64 物理值可能丢精度（两份 README 均已注明）。

### 2.4 Lead 实施裁决（详见设计文档附录 B，此处摘要）

1. **MCAP_IMPLEMENTATION 双实现 TU 链接阻断**：上游 v2.2.0 的 .inl 定义非 inline，每个 exe 必须恰好一个实现 TU。`mcap_recorder.cpp` 以 `XCP_MCAP_RECORDER_NO_MCAP_IMPL` 守卫；tests/CMakeLists.txt 对编入测试目标的该源文件设同名编译定义（目录作用域，不影响 xcp_master 工具目标）；录制测试 TU 自带实现、转换测试由 `mcap_json_convert.cpp` 提供实现；两测试目标另加 `MCAP_PUBLIC=`（空）中和 Windows dllimport。
2. **§4.1 事件元数据补齐**（设计内部不一致，按 §4.1 意图补齐，非设计变更）：`mcap_recorder.hpp` 新增 `RecordedEventMeta{name,short_name,type,max_daq_list,time_cycle,time_unit}`（原始码不换算）与 `RecorderDescription.events`；RegisterChannel 命中 events 时补写 event_name/event_short_name/event_type/time_cycle/time_unit/max_daq_list 共 6 键（加 event_channel/daq_list/odt 共 9 键）；main.cpp RecordStart 从 `events_` 填充；测试 RecordReadBackFullFidelity 断言全部 9 键。
3. main 侧新增 `recorder_path_`/`recorder_pushed_` 成员（status 需路径+实时计数）：接受，属 main 侧实现细节，未改录制器公开接口。
4. `conversion_json`/`memory_segment_json` 内部 JSON 形状由 main.cpp 集成侧自定（unit 在 conversion 顶层）；转换侧按 `conversion.unit` 读取、测试已核对一致：接受。
5. **terminate 截断语义的测试断言修正**（产品代码不改，见 §3.4）。

## 3. 构建与测试结果（Lead build-verify 统一执行，如实记录）

### 3.1 构建（按 AGENTS.md：先 clean 再 Release）

```bash
cmake --build cmake-build-release --target clean
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release -DLIBXCP_BUILD_TOOLS=ON
cmake --build cmake-build-release -j 4
```

- 455 个目标全部构建成功，BUILD_EXIT=0。
- mcap v2.2.0 经根 CMakeLists.txt FetchContent 拉取成功（`mcap::headers` INTERFACE，`MCAP_COMPRESSION_NO_LZ4`/`MCAP_COMPRESSION_NO_ZSTD`）。
- 新增代码零编译告警（构建日志 333 条 warning 均为既有 thirdparty/test_main 噪声）。

### 3.2 新增测试：32/32 通过（Release，类型修复后复跑）

- `XcpMasterMcapRecorderTest`：18 用例全过，含 `RecordReadBackFullFidelity` 对设计 §4.1 全部 9 个 channel metadata 键的断言。
- `XcpMcapExportTest`：14 用例全过（原 13 个 + 新增 `ConvertTextualJsonSchemaTypes`；`ConvertOutputJsonSchemaStructure` 校验属性与数组 `items.type` 为单一字符串及具体推断类型）。
- 上一行数、此节复测与 §6 测试数据均来自 Lead 最终构建验证输出；首轮实现阶段曾为 31/31（转换 13 用例）。

### 3.3 既有回归：262 个 XcpMaster|Measurement 相关用例 100% 通过、0 失败

- 2 个跳过：AgIntegration 参数化用例为既有 GTEST_SKIP；XcpMasterWiring 因沙箱禁止 pty（out of pty devices）按脚本设计以 77 跳过。
- XcpMasterWiring 已在允许 pty 的环境单独真实运行：ALL PASS（含跨端点连接/自动恢复/no_tsan_warning），端到端验证了修改后的 xcp_master 可执行文件。

### 3.4 唯一修复：测试断言修正（产品代码未改）

`ConvertBadMessageTerminatesOutput` 原断言「坏消息输出必能被 reader.open 打开」实测不成立：mcap v2.2.0 `McapWriter::terminate()` 丢弃未落盘的 chunk 缓冲（writer.inl:499），坏消息输出仅剩 magic+Header 共 42 字节，小于 `McapReader::open` 要求的最小长度 MinHeaderLength(25)+FooterLength(37)=62 字节（reader.inl:306、internal.hpp:13-23），open 直接返回 FileTooSmall。设计 §7 的不变量是「截断非有效文件（无 summary/footer）」而非「open 必成功」。已修正该用例与 `ConvertTruncatedInputFailsClosed` 的防御分支：open 成功 → 断言无 summary/footer；open 失败 → 断言错误码恰为 FileTooSmall。裁决记入设计文档附录 B 第 5 条。录制侧 MissingVariableMetaFailsClosed 不受影响（Open 时直写 Metadata/Attachment，文件已 ≥62 字节）。

### 3.5 CLI 冒烟与收尾修补

- `xcp_mcap_export --help` 正常输出用法文本（参数个数非 3 走用法分支）。
- Lead 补齐 5 个新文件缺失的末尾换行（`xcp_daq_frame_codec.hpp`、`mcap_json_convert.hpp`、`tools/mcap_export/main.cpp`、`tools/mcap_export/CMakeLists.txt`、`xcp_mcap_export_test.cpp`）；补齐后增量重建复跑新增测试 31/31 仍全过。

### 3.6 行尾与改动规模（git diff --numstat 核对，无整文件行尾转换）

- 代码改动（已跟踪文件）：`CMakeLists.txt` 29/0、`tests/CMakeLists.txt` 52/0、`tools/CMakeLists.txt` 2/0、`tools/xcp_master/CMakeLists.txt` 7/2（CRLF 保留）、`tools/xcp_master/main.cpp` 460/2（CRLF 保留），合计 550+/4-。
- 文档改动（含类型修复后的 docs 步骤）：[tools/xcp_master/README.md](tools/xcp_master/README.md) 30/0、[tools/xcp_master/README_en.md](tools/xcp_master/README_en.md) 30/0，均纯增量、CRLF 完整保留（实测 CRLF==行数、无裸 LF）；[tools/mcap_export/README.md](tools/mcap_export/README.md)（67 行）与本文（141 行）均为本次新建的未跟踪 LF 文件（CR=0）。
- 新文件全部 LF、单一行尾、末尾换行齐全；新文件未跟踪，不出现在 `git diff --numstat` 中，行数见 §2.1 实测。

## 4. 文档交付清单（设计 §9）

| 文件 | 状态 | 内容 |
| --- | --- | --- |
| [tools/xcp_master/README.md](tools/xcp_master/README.md) | 修改（CRLF 保留，+30 行，171 行） | mcap FetchContent/离线 `FETCHCONTENT_SOURCE_DIR_MCAP`；record 三命令；「MCAP 录制与 Foxglove 转换」章节：有损队列、fail-closed、自动收尾、raw+物理值+元数据、xcp-daq-frame 编码、topic/metadata/Schema/Metadata/Attachment 概要、单类型 Schema/invalid null/JS Number 精度、指向转换工具 |
| [tools/xcp_master/README_en.md](tools/xcp_master/README_en.md) | 修改（CRLF 保留，+30 行，184 行） | 与中文逐节对应（含单类型 Schema/invalid null/JS Number 精度） |
| [tools/mcap_export/README.md](tools/mcap_export/README.md) | 新建（LF，67 行） | 构建、用法与退出码、转换规则（单类型 Schema 推断：array/tabverb→string/STRING→string/BOOLEAN→boolean/其余→number，不声明 null）、Foxglove 打开/Raw Messages/Plot 路径示例（`/event/<ch>/daq/<list>/odt/<odt>.<变量名>`）、JS Number 2^53 精度限制 |
| `code-plan/xcp_master_MCAP录制与Foxglove转换.md` | 新建（LF） | 本文：修改内容 + 测试结果 + §6 Foxglove 类型修复与复测 |

## 5. 范围外（设计 §10，未实施）

不压缩（后续如需 LZ4/Zstd 去宏并 FetchContent 引入即可，文件格式不变）；转换不做 raw/元数据输出模式、不做 Protobuf/FlatBuffers、不做 Foxglove 扩展插件；不做录制中变更观测集（DAQ 运行期本就禁止 Add/Remove）；不改 thirdparty；未接入真实 ECU 联测（XcpMasterWiring 的 pty 环境真实运行已执行并通过，证明修改后的 xcp_master 端到端可运行）。

## 6. Foxglove 类型修复（Unsupported type）

### 6.1 根因与修复决策

- **现象**：Foxglove 打开转换后的 MCAP 报 `Unsupported type`。根因在设计 §6.2 第 4 条写下的联合数组 type：`BuildOutputSchema` 给每个 property 和数组 `items` 的 `type` 写成 `["number","integer","boolean","string","array","null"]`，但 Foxglove 的 jsonschema→datatype 只接受单一字符串 `type`。
- **修复决策（Lead 裁决，覆盖设计 §6.2 第 4 条）**：新增纯函数 `InferJsonType(meta)` 返回单一字符串：`is_array` → `"array"`（`items.type` 按去掉数组标记后的元素元数据推断）；`conversion.kind == "tabverb"` 或 `data_type == "STRING"`（大小写不敏感；`tabverb` 优先于 `BOOLEAN`）→ `"string"`；`data_type == "BOOLEAN"`（大小写不敏感）→ `"boolean"`；其余（数值、缺失或未知 `data_type`）→ `"number"`。类型只按 A2L 元数据推断，不按运行时物理值猜测。
- **不推断 integer**：Foxglove 会把 integer 映射为 int32/uint32，截断 64 位物理值；统一 `number` 对应 float64，仍受 JS Number 2^53 精度限制（录制原件与转换输出 JSON 仍保留整数精度）。
- **不声明 null**：invalid 运行时仍输出 `null`（`SampleToJson` 未改），Foxglove 容忍；Schema 只为正常值域声明类型，`required` 仍列全部变量名。
- **不改动范围**：录制器、codec、thirdparty、libxcp 主库、公开接口签名、CMake 集成方式均不改。

### 6.2 修改文件

| 文件 | 增/删 | 行尾 | 内容 |
| --- | --- | --- | --- |
| `tools/mcap_export/mcap_json_convert.cpp` | 本次修复（558 行） | LF | `VariableSchemaMeta` 增 `data_type`/`conversion_kind`；`ParseInputSchema` 读两字段；新增 `ToAsciiLower`、`InferJsonType`；`BuildOutputSchema` 每 property/`items` 写单一 `type`，无 `integer`/`null` 联合数组；`SampleToJson` invalid→null 不变 |
| `tests/xcp_mcap_export_test.cpp` | 本次修复（1034 行，含夹具修复） | LF | 新增 `ConvertTextualJsonSchemaTypes`；`ConvertOutputJsonSchemaStructure` 校验单一字符串 type 与各具体推断类型，夹具 `ECU::note` 的元数据补 `STRING` |
| [tools/mcap_export/README.md](tools/mcap_export/README.md) | 文档补充（67 行） | LF | 转换规则补单类型推断与 invalid null 说明；已知限制补元数据推断与 64 位注意事项 |
| [tools/xcp_master/README.md](tools/xcp_master/README.md) | 30/0（相对既有 README；其中转换说明补充单类型 Schema、invalid null 与 JS Number 2^53） | CRLF 保留（171 行） | 录制章节转换说明段 |
| [tools/xcp_master/README_en.md](tools/xcp_master/README_en.md) | 30/0（相对既有 README；其中转换说明补充单类型 Schema、invalid null 与 JS Number 2^53） | CRLF 保留（184 行） | 与中文对应的英文转换说明段 |

### 6.3 测试与修复记录（Lead 构建验证实际输出，如实记录）

- **构建**：clean（479 文件）→ Release 配置（`-DLIBXCP_BUILD_TOOLS=ON`，`CONFIG_EXIT=0`）→ 全量构建 455 目标 `BUILD_EXIT=0`。tests 代理自报的 `kScalarTypes` 编译问题经复核不存在：最终落盘文件 `tests/xcp_mcap_export_test.cpp:593-598` 已含该映射，首次构建即通过，无需修复。
- **首轮新增测试**：`ctest -R "XcpMasterMcapRecorderTest|XcpMcapExportTest"` 32 用例 31 过 1 败。失败为 `XcpMcapExportTest.ConvertOutputJsonSchemaStructure`（`tests/xcp_mcap_export_test.cpp:617`）：`ECU::note` 期望 `"string"` 实得 `"number"`。根因是测试夹具用 `MakeMeta` 默认 `data_type="SLONG"` 构造 `note`，样本物理值却是字符串；类型按 A2L 元数据推断（设计决策），输出 `number` 正确、夹具元数据错误。
- **夹具修复**：Lead 直接改 `tests/xcp_mcap_export_test.cpp:510-515`，为 `note` 显式设 `meta.data_type="STRING"`（附注释说明按元数据推断）。重编 `XcpMcapExportTest` 后复跑：**32/32 全绿**（录制器 18 + 转换 14，含新增 `ConvertTextualJsonSchemaTypes` 覆盖 STRING/BOOLEAN 大小写、tabverb 优先、缺失回退 number、u64 2^32 不截断）。这是测试夹具问题，非转换器产品缺陷。
- **相关回归**：`XcpMasterSymbolPolicyTest|Measurement` 首轮 2 败（`ExampleMeasurementDemo`/`ExampleCppDemoMeasurement`），因环境残留 `xcp_slave` PID 1991 占用 UDP 5555，测试脏端口守卫拒绝取证（非代码缺陷）；kill 1991 后复跑 **124/124 全绿**。
- **全量回归**：**1580 用例 100% 通过 0 失败**（4 个未运行：1 Disabled + 3 Skipped，均为既有状态），总耗时 423s。
- **行尾核对（Lead 最终 `git diff --numstat` + CR 计数）**：新文件全 LF（CR=0）：`mcap_json_convert.cpp`(558)/`.hpp`(44)/`main.cpp`(43)、`xcp_mcap_export_test.cpp`(1034)、`xcp_master_mcap_recorder_test.cpp`(944)、`mcap_recorder.cpp`(541)/`.hpp`(171)、`xcp_daq_frame_codec.hpp`(513)；CRLF 保留（CR==行数）：`tools/xcp_master/CMakeLists.txt`(41)、`README.md`(171)、`README_en.md`(184)、`main.cpp`(5762)；整体 tracked diff 仅对应实际改动（CMakeLists.txt +29/-0、tests/CMakeLists.txt +52/-0、tools/CMakeLists.txt +2/-0、tools/xcp_master/CMakeLists.txt +7/-2、README 两份、main.cpp +460/-2），无整文件行尾转换。
