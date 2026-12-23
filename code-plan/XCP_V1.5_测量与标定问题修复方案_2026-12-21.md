# XCP V1.5 测量与标定问题修复方案

2026-12-21 · libxcp Master · 状态：**F1–F3 均已实施完成**（2026-12-22；决策 D1–D5 已批准，记录见 §2.1，未决定项见 §2.2）

依据：[XCP V1.5 协议层测量与标定需求评估](XCP_V1.5_测量与标定需求评估_2026-12-21.md)（同日静态分析，M1/M2/M3/C1/C2/C3）。本方案给出逐项修复设计、决策点、测试计划与实施批次；所有引用行号已在本轮重新读码核实。批准前不写代码（AGENTS.md 硬性规则）。

## 0. 范围与批次

| 批次 | 覆盖问题 | 优先级 | 内容 |
|---|---|---|---|
| F1 | M1 + M2 | P0 | DTO 解码器按规范把 CTR/TS 限定在每采样周期首 ODT；默认口径改为规范一致 |
| F2 | M3 | P1 | 高层测量规划按 MIN_DAQ 起始编号；Absolute 门槛同步（✅ 2026-12-22 完成）|
| F3 | C1 + C2 + C3 | P1 | XcpMaster 门面薄转发校验/保存/块写开关；标定闭环文档化（不改写入语义）（✅ 2026-12-22 完成）|

**本轮明确不做**（见 §10）：DAQ STORE/RESUME 高层续采、多 ECU 时间同步、非首 ODT 时间戳锚点传播、写后自动回读、STIM、性能承诺。

## 1. 本轮复核新增证据

规范锚点（docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md）：

- L2496：「For DAQ direction, DTO CTR mode means that the slave inserts a counter into the DTO packet for the first ODT of a DAQ list. Which counter is inserted is a property of the event channel…」→ CTR 仅首 ODT，且计数器归属事件通道。
- L2510：WORD aligned 时 CTR 在「the first DTO of the DAQ list」取代 FILL 字节。
- L2534：「…transmits the current value of its clock in the DTO packet for the first ODT of a DAQ cycle」→ TS 仅首 ODT，**规范未给 Absolute 例外**。

实现现状（缺陷定位）：

- src/daq/dto_envelope_decoder.cpp:137-139：RelativeWordAligned 的 `merged_counter_offset = 1U` 只看 `counter_enabled`，无首 ODT 条件。
- src/daq/dto_envelope_decoder.cpp:151-160：其余模式尾随 CTR 同样无首 ODT 条件 → **M1**。
- src/daq/dto_envelope_decoder.cpp:166-171：`ts_present` 要求 `timestamp_relative_first_only` 为真且 `identification_field_type != Absolute` 且 `identity.odt != first_odt` → **M2**（默认关闭 + 排除 Absolute）。
- include/libxcp/daq/dto_envelope_types.hpp:130-135：`timestamp_relative_first_only = false`（默认每帧带 TS 的 v0.2 旧口径）。
- include/libxcp/measurement/measurement_session.hpp:233-234：`m_timestamp_first_odt_only_{false}`；setter 在 :160 `SetTimestampFirstOdtOnly(bool)`。
- src/measurement/measurement_session.cpp:517-533：worker 布局 `counter_enabled = m_counter_active_`、`first_odt = Absolute ? m_first_pid_ : 0`，整组帧共用一份 layout。
- src/measurement/measurement_session.cpp:604-624：计数连续性按 daq_list 记 `last_counters`，仅在 `envelope.counter.has_value()` 时推进。
- src/measurement/measurement_planner.cpp:255,298-299：`daq_list_counter = 0` 起编（注释「序号从 0..N-1（ConfigureDaqListsDynamic 硬门槛）」已过时）。
- src/measurement/measurement_session.cpp:263-267：Absolute 门槛 `daq_lists.size() != 1 || front().daq_list != 0`。
- src/xcp_master.cpp:1153-1170：底层 F-05 已按 `[MIN_DAQ, MIN_DAQ+n-1]` 校验（未取证按 0 保守）→ M3 只需修高层。

本轮新发现（影响设计取舍）：

1. **XCPlite 不支持 DTO CTR**：thirdparty/XCPlite/src/xcplite.c:2618-2619 对 `DAQ_MODE_DTO_CTR` 等位回 `CRC_OUT_OF_RANGE`（"none of these modes implemented"）；:2620-2621 TIMESTAMP 固定开启。故 CTR 首 ODT 化**不影响 XCPlite 互操作**；其 TS 实然即首 ODT（D13），默认翻转反而与其一致。
2. **QueryDaqProcessorInfo 是零缓存薄转发**：src/xcp_master.cpp:1408-1410 直接 `m_executor_->ExecuteGetDaqProcessorInfo()`；内部缓存只在 ConfigureDaqList(:790-798)/ConfigureDaqListsDynamicImpl(:1130-1138) 填充，Connect 复位(:431)。Prepare 取证会多一次可选命令往返（见 §4 取舍）。
3. **门面无需新增 include 即可转发标定类型**：include/libxcp/xcp_master.hpp:19 已 `#include "libxcp/memory_access.hpp"`；`CalibrationVerificationStatus/Result` 在 include/libxcp/memory_access.hpp:24/:44，`CalibrationStoreStatus/Result` 在 :64/:73。
4. **既有测试受影响面已摸清**（详见 §6）：tests/measurement_counter_test.cpp 全部用 rel_odt=0（首 ODT），不受影响；tests/dto_envelope_decoder_test.cpp 有 5 个用例在**非首 ODT** 上断言 CTR/TS，需更新；xcplite 系测试已显式 `timestamp_relative_first_only=true`、`counter_enabled=false`，不受默认翻转影响；tools/ 下无 `SetTimestampFirstOdtOnly`/`SetDtoCounterEnabled` 调用（grep 无匹配）。

## 2. 决策点

| # | 问题 | 推荐 | 备选 | 理由 | 状态 |
|---|---|---|---|---|---|
| D1 | CTR 首 ODT 门控如何落地 | 规范为默认：新增 `DtoFrameLayout::counter_first_odt_only = true`，false 为逐帧旧口径逃生门 | 仅加 opt-in 开关、默认不变 | 规范 L2496/L2510 明确；XCPlite 不支持 CTR，无互操作风险；默认不合规会把 M1 留给每个直调解码器的调用方 | **已批准** |
| D2 | TS 默认与 Absolute | `timestamp_relative_first_only` 默认 false→true，语义扩展到 Absolute（字段名保留，更新 Doxygen）；会话 `m_timestamp_first_odt_only_` 默认 true | 保持 opt-in | 规范 L2534 无 Absolute 例外；XCPlite D13 实然首 ODT；opt-in 不改默认等于没修 M2 的通用场景。~~改名会破坏公开 API，不做~~ → **后经 P1-4 复评改为改名**（与桥接层同名，消除两套实现口径分歧）| **已批准**（D2a+D2b；D2c 于批次18 P1-4 修订） |
| D3 | 门面新增 3 个转发接口 | `VerifyMemoryBytes` / `RequestCalibrationStore` / `SetBlockModeEnabled` 薄转发（AGENTS.md 要求新接口须明确批准；**2026-12-21 已获用户批准**） | 只补文档、让业务绕到底层 | 底层能力已存在，门面是唯一公开入口；先例：批次14 取证薄转发（include/libxcp/xcp_master.hpp:542-545「零策略、零新逻辑」）。**不**加 WriteAndVerify 组合接口，避免语义膨胀 | **已批准** |
| D4 | MIN_DAQ>0 时的 Absolute 门槛 | 放宽为「单列表且编号 == min_daq」 | min_daq>0 时直接拒绝 Absolute | FIRST_PID 换算与列表编号无关；高层本就限单列表，拒绝会无谓缩小能力面 | **已批准**（A：放宽门槛） |
| D5 | WriteMemoryBytes 是否自动校验 | **不改**写入语义；文档化「写→校验→页→保存」四态链 | 写后自动 VerifyBytes | 自动校验翻倍读流量、改变既有语义；Indeterminate/Mismatch 的处置必须由调用方决策（评估报告 C1） | **已批准**（不改写入语义） |

### 2.1 决策记录

| 日期 | 决策 |
|---|---|
| 2026-12-21 | 方案初次交付：用户选择「仅留方案，暂不实施」，文档归档 |
| 2026-12-21 | 用户批准 D3（门面 3 个薄转发），要求更新方案并盘点未决定项；D3 批准为**设计批准**，实施时机仍未指示 |
| 2026-12-21 | 用户批准 D1（CTR 首 ODT 规范默认 + 逃生门）；D2 暂缓再议（TS 默认翻转与 Absolute 扩展，见 §2.2 拆分） |
| 2026-12-21 | 用户批准 D2a+D2b（TS 默认翻转 + Absolute 扩展），D2c 命名保持无异议；F1 决策点全部批准，设计冻结待实施指令 |
| 2026-12-21 | 用户批准 D4-A（Absolute 门槛放宽为「单列表且编号==min_daq」）；F2 决策点全部批准，设计冻结待实施指令 |
| 2026-12-21 | 用户批准 D5（不改 WriteMemoryBytes 写入语义，文档化四态链）；D1–D5 全部定案，三批次设计冻结，仅剩实施时机未决 |
| 2026-12-21 | 用户确认**继续暂缓实施**；方案保持归档，D1–D5 批准记录在案，待后续实施指令 |
| 2026-12-22 | 用户指令实施 F1；三处复评（P1-3 拆字段、P1-4 改名、golden 追加第 2 个 ODT）后落地，见 [F1 实施记录](XCP_V1.5_批次18_F1_DTO首ODT门控_实施记录.md) |
| 2026-12-22 | 用户指令实施 F2；实施中发现方案未列的同类缺陷 1 处（Absolute 启动写死列表 0），一并修复，见 [F2 实施记录](XCP_V1.5_批次18_F2_MIN_DAQ规划_实施记录.md) |
| 2026-12-22 | 用户指令实施 F3；三个薄转发 + README 四态小节 + 新增 `tests/calibration_facade_test.cpp` 14 例，D5 保持 `WriteMemoryBytes` 不改，见 [F3 实施记录](XCP_V1.5_批次18_F3_标定闭环_实施记录.md) |

### 2.2 未决定项清单（截至 2026-12-21）

| 项 | 所属批次 | 内容 | 未决的影响 |
|---|---|---|---|
| 实施时机 | 全局 | 用户已明确确认继续暂缓（2026-12-21）；D1–D5 批准、设计冻结 | 任何批次均不写代码，待后续实施指令 |

> **状态回填（2026-12-23）**：上述「实施时机」项已解除。2026-12-22 用户逐批下达实施指令，F1（D1/D2，[实施记录](XCP_V1.5_批次18_F1_DTO首ODT门控_实施记录.md)）、F2（D4，[实施记录](XCP_V1.5_批次18_F2_MIN_DAQ规划_实施记录.md)）、F3（D3/D5，[实施记录](XCP_V1.5_批次18_F3_标定闭环_实施记录.md)）均已完成，无遗留未决定项；F1 两项未覆盖测试已于 2026-12-23 补齐（[补测记录](XCP_V1.5_批次18_F1补测与状态回填_实施记录.md)）。

F1（D1/D2）、F2（D4）、F3（D3/D5）决策点已全部批准；三个批次均已实施完成（2026-12-22），不再处于「只待实施指令」状态。F3 文件集与 F1/F2 互不重叠（§9），已独立完成。

非用户决策项（实施时核对任务，不需批准）：tests/a2l_golden_test.cpp ODT 位置核对（§3.5）、README 旧默认描述核对（§6）、新增测试文件命名（§3.5 已给建议）。

## 3. 批次 F1：M1 + M2 解码规范符合性

> 决策状态：D1/D2 已批准（2026-12-21；D2 = D2a 默认翻转 + D2b Absolute 扩展，D2c 命名保持）。本批次已实施完成（2026-12-22，见 [F1 实施记录](XCP_V1.5_批次18_F1_DTO首ODT门控_实施记录.md)）；§3.5 的两项未覆盖测试已于 2026-12-23 补齐。

### 3.1 布局类型（include/libxcp/daq/dto_envelope_types.hpp）

`DtoFrameLayout` 变更（Doxygen 中文注释同步）：

```cpp
bool counter_first_odt_only = true;   ///< CTR 仅随采样周期首 ODT 帧（规范 Figure 55/56）；
                                      ///< false = 逐帧旧口径（非规范 Slave 逃生门）
bool timestamp_first_odt_only = true;       ///< 默认改为 true；语义扩展至 Absolute
                                            ///< （批次18 P1-4 改名为与桥接层一致）：
                                      ///< TS 仅随首 ODT 帧（规范 Figure 58），false = 每帧旧口径
```

### 3.2 解码器（src/daq/dto_envelope_decoder.cpp）

在识别字段头长预检之后、识别模式 switch 之前计算首 ODT 判定（dto[0] 此时已保证可读）：

```cpp
// 规范 §7.1.2.2/§7.1.2.3：CTR 与 TS 只出现在每采样周期的首 ODT。
// 相对模式：相对 ODT 号 0 即首 ODT；Absolute：PID == FIRST_PID。
const bool is_first_odt =
    (frame_layout.identification_field_type == IdentificationFieldType::Absolute)
        ? (frame_layout.first_pid.has_value() &&
           dto[0] == *frame_layout.first_pid)   // 批次18 P1-3：判定只看 first_pid
        : (dto[0] == 0U);
const bool counter_present =
    frame_layout.counter_enabled &&
    (!frame_layout.counter_first_odt_only || is_first_odt);
```

- RelativeWordAligned 分支（现 :137-139）：`if (counter_present) merged_counter_offset = 1U;` —— 非首 ODT 的 FILL 字节**不读作 CTR、不计缺口**。
- 尾随 CTR（现 :151-160）：`else if (counter_present) { …消费 1 字节… }`。
- TS 条件（现 :166-171）替换为：

```cpp
const bool ts_present =
    frame_layout.timestamp_enabled &&
    (!frame_layout.timestamp_first_odt_only || is_first_odt);
```

去掉 Absolute 排除项。位宽合法性校验、越界防御、字节序读取（ReadOrdered）均不变。

### 3.3 会话（include/libxcp/measurement/measurement_session.hpp、src/measurement/measurement_session.cpp）

- `m_timestamp_first_odt_only_` 默认 false→true（:233-234）；`SetTimestampFirstOdtOnly`（:160）注释更新为「规范默认首 ODT；false 仅用于每帧带 TS 的非规范 Slave」。
- WorkerLoop 布局构造（:517-533）**结构不变**：门控由解码器按帧内身份完成，`counter_enabled = m_counter_active_` 回读硬门（B2）保留；更新 :531-533 旧口径注释。

### 3.4 语义后果（须写入实现记录与 README）

- `MeasurementFrame.counter` 仅在首 ODT 帧有值；非首 ODT 帧 `counter=nullopt`、`counter_lost_before=0`。
- 计数统计每采样周期推进一次（首 ODT），delta=1 连续语义不变；多列表共享事件通道时，各列表首 ODT 每周期各出现一次，按列表记连续性仍成立（CTR 归属事件通道，规范 L2496）。**已知边界**：prescaler>1 时计数器步进未取证，维持「不猜」，不做补偿。
- 非首 ODT 帧 `raw_timestamp=nullopt`、`timestamp_valid=false`（现状保持；锚点传播见 §10 不做项）。
- 规划器容量预算**不变**：非 aligned 模式仍为 CTR 预留 1 字节——MAX_DTO 必须容纳最坏帧（首 ODT）。

### 3.5 测试

更新（tests/dto_envelope_decoder_test.cpp，5 个用例在非首 ODT 断言 CTR/TS）：

| 用例（行号） | 现状 | 更新方式 |
|---|---|---|
| CounterByteParsedAfterIdField(:160) | Absolute ODT=0x01 带 CTR | 改首 ODT 帧；另加 legacy 旗标变体 |
| Timestamp32ReadLe(:178) / Timestamp64ReadLe(:196) | Absolute ODT=0x01 带 TS | 同上 |
| CounterAndTimestampTogether(:214) | Absolute ODT=0x02 带 CTR+TS | 同上 |
| CounterOverflowThrows(:313) | ODT=0x01 缺 CTR 字节期望抛错 | 改首 ODT（非首 ODT 不消费 CTR，不再抛） |

不受影响（已核实）：AlignedCounterReplacesFillByte(:350, PID=0)、NonAlignedCounterSitsAfterIdentificationField(:372, PID=0)、Motorola/Intel TS(:410/:426, ODT=0)、tests/measurement_counter_test.cpp 全部（rel_odt=0）、xcplite 系（显式 first_only=true）。tests/a2l_golden_test.cpp:1764/:1857/:1867 使用 counter_enabled，实施时核对 ODT 位置，非首则同步更新。

新增（建议 tests/dto_first_odt_test.cpp + 扩展 tests/measurement_counter_test.cpp）：

1. **字节级矩阵**：4 种识别模式 × {仅 CTR、仅 TS、CTR+TS} × {首 ODT、非首 ODT}，断言 counter/raw_timestamp 有无与净荷逐字节一致（评估报告 §5 验收行 1）。
2. **M1 最小判别例**：RelativeByte、列表 0、无 TS、每 ODT 2 字节数据；首帧 `00 00 07 11 22`、次帧 `01 00 33 44` → 次帧 payload=`33 44`、counter=nullopt。
3. WORD aligned 非首 ODT：FILL 不产生 counter、不计缺口统计。
4. legacy 逃生门：两旗标置 false 时逐帧旧口径逐字节回归。
5. 会话级多 ODT：同列表两 ODT 带 CTR+TS，路由命中、统计无伪缺口、非首 ODT 样本 timestamp_valid=false。
6. Absolute 首 ODT：FIRST_PID≠0 时首帧判定正确（dto[0]==first_odt）。

## 4. 批次 F2：M3 非零 MIN_DAQ 高层规划

> 决策状态：D4 已批准（2026-12-21，A：门槛放宽为「单列表且编号==min_daq」）。
> 实施状态：**已完成**（2026-12-22），见 [F2 实施记录](XCP_V1.5_批次18_F2_MIN_DAQ规划_实施记录.md)；全量回归 1470 项全过。

1. **Prepare 取证**（src/measurement/measurement_session.cpp:228-256 区间，planner 构造前）：

```cpp
// F2：可配置列表编号从 MIN_DAQ 起（规范 L4930-4936）。未取证按 0 保守，
// 与 ConfigureDaqListsDynamic 的 F-05 口径一致；动态能力门随后仍会拒绝
// 不支持 GET_DAQ_PROCESSOR_INFO 的 Slave。
const auto processor = master.QueryDaqProcessorInfo();
const std::uint16_t min_daq =
    processor.has_value() ? static_cast<std::uint16_t>(processor->min_daq) : 0U;
```

取舍：QueryDaqProcessorInfo 不写内部缓存（§1 证据 2），ConfigureDaqListsDynamic 仍会自查一次 → Prepare 多一次可选命令往返。Prepare 是一次性配置，接受该开销；**不改** master 缓存契约（避免动共享取证路径）。

2. **规划器**：include/libxcp/measurement/measurement_planner.hpp:87-94 构造函数追加**尾参** `std::uint16_t min_daq = 0`（默认值保持既有调用方/测试不变），新增成员 `m_min_daq_`；src/measurement/measurement_planner.cpp:255 改 `daq_list_counter = m_min_daq_`；:298 注释改为「序号从 MIN_DAQ..MIN_DAQ+N-1」。
3. **Absolute 门槛**（src/measurement/measurement_session.cpp:263-267，D4）：`front().daq_list != min_daq` 时拒绝，错误文案同步（不再写死「DAQ_LIST 0」）。
4. **过时注释同步**：include/libxcp/xcp_master.hpp:417-419「daq_list 必须严格等于下标 0..N-1」→「[MIN_DAQ, MIN_DAQ+n-1]（F-05）」。
5. **新增 tests/measurement_min_daq_test.cpp**（mock 模式参照 tests/xcp_daq_test.cpp:1162-1196 的底层 MIN_DAQ 用例）：
   - GET_DAQ_PROCESSOR_INFO 回 min_daq=2 + DYNAMIC + 合法 key_byte：两事件组规划出列表 2/3，routes.daq_list 与 DTO 路由命中正确；
   - Absolute 单列表编号 2 可 Prepare/Start；
   - min_daq=0 回归与既有行为逐字节一致；
   - 取证不可得（ERR_CMD_UNKNOWN）→ 保守 0，动态能力门照旧 UnsupportedFeature；
   - 编号不连续/越界仍被底层拒绝（复用既有底层用例，不重复造）。

> 实施补记（2026-12-22）：方案未列出但同属 M3 的缺陷 1 处——Absolute 启动路径
> `src/measurement/measurement_session.cpp:447` 写死 `StartDaqList(0U)`。列表编号
> 放宽到 MIN_DAQ 后，这会去启动一个从未配置过的列表。已改为取规划结果
> `StartDaqList(m_routes_.front().first)`，并由新增用例的 Start 段断言锁住。

## 5. 批次 F3：C1/C2/C3 标定闭环

> 实施状态：**已完成**（2026-12-22），见 [F3 实施记录](XCP_V1.5_批次18_F3_标定闭环_实施记录.md)；全量回归 1484 项全过。

> 决策状态：D3/D5 已批准（2026-12-21）。本批次已实施完成（2026-12-22，见 F3 实施记录）。

### 5.1 门面薄转发（D3 已批准 2026-12-21；2026-12-22 已实施）

include/libxcp/xcp_master.hpp 在 WriteMemoryBytes（:358-359）之后新增（补 `#include <chrono>`；返回类型已经由 :19 的 memory_access.hpp 引入）：

```cpp
/// @brief 校验已写入内容与期望字节一致（薄转发 MemoryAccess::VerifyBytes）
/// @return Match/Mismatch/Indeterminate；Indeterminate 表示未取得证据，不得判成功
[[nodiscard]] CalibrationVerificationResult VerifyMemoryBytes(
    Address address, AddressExtension extension, BytesView expected);

/// @brief 请求标定数据保存到非易失存储并观察完成（薄转发）
/// @return Completed/Pending/Unknown；Unknown 时禁止盲目重发
[[nodiscard]] CalibrationStoreResult RequestCalibrationStore(
    std::chrono::milliseconds completion_timeout);

/// @brief 显式启用/停用块传输写入（薄转发；默认关闭，语义同 MemoryAccess）
void SetBlockModeEnabled(bool enabled);
```

src/xcp_master.cpp 实现为零策略转发 `m_memory_access_->…`（先例：批次14 取证薄转发）。异常语义原样上浮（InvalidArgument/UnsupportedFeature/协议错误），不吞不包装。

### 5.2 不改写入语义（D5 已批准 2026-12-21）

`WriteMemoryBytes`（src/xcp_master.cpp:713-718）保持仅委托 WriteBytes。写成功 ≠ 校验一致 ≠ ECU 活动页生效 ≠ 断电保持，四态由调用方按 §5.4 链路显式确认。

### 5.3 测试（新增 tests/calibration_facade_test.cpp，rig 复用 tests/calibration_block_test.cpp 模式）

- 转发等价：同一 mock 场景下门面与 MemoryAccess 直调结果一致（BUILD_CHECKSUM 命中→Match；本地不可复现→读回后备；读回不符→Mismatch；读回通信失败→Indeterminate）；
- 保存：GET_STATUS 位清除→Completed；观察超时→Pending；观察期通信失败→Unknown 且不重发；ERR_CMD_UNKNOWN→UnsupportedFeature；
- 块写开关：开启后能力齐备走块序列、协商不满足退回逐块（与底层口径一致）；
- 参数非法（空 expected、非 AG 整数倍、timeout<=0）原样抛 InvalidArgument。

### 5.4 文档（C3，无代码）

README 增补「标定闭环四态」小节：写响应 → VerifyMemoryBytes 读回一致 → GET_CAL_PAGE 确认 ECU 活动页（ECU/XCP 读写权限独立，规范 L1404-1410）→ RequestCalibrationStore + 授权台架断电复核；FREEZE 只选择保存涉及段（规范 L4346）。位修改/复制页响应丢失不盲目重放（既有测试 tests/xcp_master_integration_test.cpp:1014-1241 口径）。

## 6. 兼容性与行为变更清单

| 变更 | 旧 | 新 | 逃生门 |
|---|---|---|---|
| DtoFrameLayout.counter_first_odt_only | （无字段，逐帧） | 默认 true（规范） | 置 false |
| DtoFrameLayout.timestamp_first_odt_only | 默认 false，仅相对模式 | 默认 true，全模式 | 置 false |
| MeasurementSession 首 ODT TS 默认 | false | true | SetTimestampFirstOdtOnly(false) |
| MeasurementFrame.counter | 每帧有值（启用时） | 仅首 ODT 帧有值 | — |
| 规划列表编号 | 0 起 | MIN_DAQ 起（取证值） | — |
| Absolute 门槛 | 编号必须 0 | 编号必须 min_daq | — |
| 门面 | 无校验/保存/块写入口 | 3 个薄转发 | — |

受影响既有测试：§3.5 表列 5 例 + a2l_golden 待核；其余已核实不受影响。README 测量章节若描述了旧默认，实施时同步。库 VERSION 2.0.0 不动（行为修复，变更记录入 code-plan）。

## 7. 构建与测试流程（每批次）

```bash
cmake --build cmake-build-release --target clean   # 完整编译前先清理（AGENTS.md）
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release
cmake --build cmake-build-release -j 4
ctest --test-dir cmake-build-release --output-on-failure
```

只用 Release 跑测试；不运行 install/Debug/bin 下测试。每批次全量回归 + 新增用例通过后才进入下一批次。

## 8. 过程约束（AGENTS.md）

- 本方案经用户批准前不写任何代码；D1–D5 已全部获明确批准（2026-12-21），三批次设计冻结，获实施指令后方可动工。
- 所有新增/修改的接口、成员、代码段补 Doxygen 中文注释。
- thirdparty 一律不改（XCPlite 仅作只读证据）；**例外**：`thirdparty/a2l-sdk`
  按 AGENTS.md 允许修改——其 `a2lbridge` 是同一协议缺陷的第二套实现
  （`EnvelopeExtraBytes` 同样逐帧计算 CTR/TS），F1 必须同步修复，
  否则 `A2lGoldenTest.DtoEnvelopeMatrix`（直接调 `IDaqLayout::Decode`）失效。
- 不重构已完成代码；改动限于本方案列出的文件。
- git 仅 diff/branch；不做提交（除非另行指示）。
- 每批次完成后在 code-plan/ 生成实施记录 markdown（改动清单 + 测试结果）。

## 9. 风险与回退

- 默认翻转可能影响依赖「每帧 TS」旧口径的下游：逃生门保留，变更清单 §6 随实现记录发布。
- a2l_golden 黄金帧若含非首 ODT CTR/TS，需逐帧核对后更新，防止把错误布局固化进黄金基准。
- Absolute 门槛放宽（D4）依赖 FIRST_PID 映射正确性，由 F2 新增 mock 用例验证后再放行。
- 三批次文件集互不重叠（F1 解码/会话默认，F2 规划/取证，F3 门面/文档），可按批次文件级回退。

## 10. 本轮明确不做（留待后续立项）

1. DAQ STORE/RESUME 高层续采流程（评估报告「其他边界」；请求位已定义 include/libxcp/protocol_types.hpp:929-930）。
2. 多 ECU 统一时间轴/同步精度验收。
3. 非首 ODT 采样的时间戳锚点传播（属新能力，改变回调语义，需单独决策）。
4. 写后自动回读 / WriteAndVerify 组合接口（D5）。
5. STIM 方向、Absolute 多列表路由（需路由层逐列表 FIRST_PID）。
6. 任何性能指标承诺（采样率/丢帧率/写入时延需项目定义后另行验收）。

## 11. 验收映射（对齐评估报告 §5）

| 报告验收行 | 本方案覆盖 |
|---|---|
| 行 1：多 ODT CTR/TS 四模式矩阵 | F1 §3.5 新增 1/2/3/5/6 |
| 行 1：写入/拒写/响应丢失/回读不符 | F3 §5.3 + 既有 tests/xcp_master_integration_test.cpp:1014-1241 回归 |
| 行 2：MIN_DAQ=0/2 规划与手工对照 | F2 §4.5 |
| 行 2：保存四态 + 断电复核 | F3 §5.3（库内）；断电复核属台架，库外 |
| 行 3：并发/性能 | 本轮不做（§10.6） |
