# XCP V1.5 批次18 F1 补测与状态回填实施记录

2026-12-23 · libxcp Master · 对应方案：[XCP V1.5 测量与标定问题修复方案](XCP_V1.5_测量与标定问题修复方案_2026-12-21.md) §3.5、[F1 实施记录](XCP_V1.5_批次18_F1_DTO首ODT门控_实施记录.md) §4.2/§7

## 1. 任务与结论摘要

用户 2026-12-23 指令「同意，一次把 任务 1 和 任务 2 都做掉」，一次完成：

| 任务 | 状态 |
|---|---|
| 任务 1：回填三处过时文档状态（方案 §2.2、§3/§5 状态注释、F1 记录 §7） | ✅ 完成 |
| 任务 2：补齐 F1 §4.2 自述未覆盖的两项测试（§3.5-1 全矩阵、§3.5-5 会话级多 ODT） | ✅ 完成，2 个用例 |
| 只改测试与文档，不改产品代码 | ✅ 无产品代码改动 |
| 全量回归 | ✅ 1486 项 100% 通过（0 failed；1 Disabled + 2 Skipped 为既有） |

## 2. 任务 2：两项补测

### 2.1 §3.5-1 四模式 × 信封组合 × 首/非首 ODT 全矩阵

文件：`tests/dto_envelope_decoder_test.cpp`（原 788 行 → 900 行，纯追加，LF 行尾）

用例：`DtoEnvelopeDecoder.FirstOdtGatingMatrixCoversEveryModeAndEnvelope`

- 维度：4 种 `IdentificationFieldType`（Absolute / RelativeByte / RelativeWord /
  RelativeWordAligned）× 3 种信封段（仅 CTR、仅时间戳、CTR+TS）× 首/非首 ODT，
  共 **24 格**（F1 记录 §4.2 原文写「12 格」是笔误，按 4×3×2 应为 24 格，已一并更正）。
- 每格断言：`counter` 与 `raw_timestamp` 只在首 ODT 帧有值、非首 ODT 帧为 `nullopt`；
  `identity.odt`/`daq_list` 与净荷 3 字节逐字节一致。
- 关键构造：Absolute 用 `first_pid=0x20` 构首 ODT（PID 0x20/0x21）；
  RelativeWordAligned 的 FILL 槽位在「首帧且启用计数器」时放 CTR（0x5A），
  非首帧或未启用时放自由填充值 0xAA；净荷 `{0x11,0x22,0x33}`、CTR=0x5A、
  16 位时间戳=0x0102（小端 0x02,0x01）。

### 2.2 §3.5-5 会话级多 ODT

文件：`tests/measurement_counter_test.cpp`（原 514 行 → 607 行，+93 行，CRLF 行尾）

新增辅助：`MakeBareFrame(daq, rel_odt, payload)`，构造不带 CTR/TS 的 RelativeWord
非首 ODT 帧（`[rel_odt][daq][0x00][payload]`）。

用例：`MeasurementSessionCounter.TwoOdtCycleCounterAndTimestampOnlyOnFirstOdt`

- 同一 DAQ List 规划 2 个 ODT：`EngineSpeed`（4B）→ ODT0，新增的
  `EngineVolume`（245B，符号 `MeasurementSymbolInfo{0x2000,0,0,245,1,false}`）
  → ODT1。依据：MAX_DTO=256、识别字段 3B、TS 4B、CTR 1B → 可用 248B；
  4+245=249 > 248，规划器开第 2 个 ODT。
- 设备桩 `CounterSlave::list_mode = 0x18`（DTO_CTR 0x08 | TIMESTAMP 0x10），
  会话同时 `SetDtoCounterEnabled(true)` 与 `SetTimestampEnabled(true)`。
- 两个周期各下发 4 帧：首 ODT 帧带 CTR+4B 时间戳（0x10/100ns、0x11/200ns），
  非首 ODT 帧无 CTR/TS。
- 断言：4 帧路由命中（ODT0 → EngineSpeed，ODT1 → EngineVolume）；首 ODT 帧
  `counter` 有值、`timestamp_valid=true`、`timestamp_source=Dto`；非首 ODT 帧
  `counter=nullopt`、`counter_lost_before=0`、`timestamp_valid=false`、
  `timestamp_raw=0`、`timestamp_source=None`，净荷 245B 首尾字节为 0x5A 且未被
  错切；统计 `dto_received=4`、`decode_errors=0`、`counter_gaps=0`、
  `counter_lost=0`（非首 ODT 不参与缺口统计，无伪缺口）。

## 3. 任务 1：文档状态回填

| 文件 | 位置 | 回填内容 |
|---|---|---|
| 方案 | §2.2 未决定项清单 | 表下补「状态回填（2026-12-23）」：实施时机已解除，F1–F3 均已完成并链接三份实施记录；原「均只待实施指令」改为「均已实施完成」，「可独立先行」改为「已独立完成」（保留 2026-12-21 的历史表格行作为记录） |
| 方案 | §3 决策状态 | 「本批次设计冻结，待实施指令」→「已实施完成（2026-12-22，见 F1 实施记录）；§3.5 的两项未覆盖测试已于 2026-12-23 补齐」 |
| 方案 | §5 决策状态、§5.1 标题 | 「待实施指令」→「已实施完成（2026-12-22，见 F3 实施记录）」；§5.1 括号改为「2026-12-22 已实施」 |
| F1 记录 | §1 摘要「§3.5 新增 6 类测试」 | ⚠️ 3/6 → ✅ 6/6 完成（附补齐说明） |
| F1 记录 | §4.2 | 由「未覆盖项」改写为「后续补测（2026-12-23 已补齐）」，记录两用例、断言、24 格纠偏 |
| F1 记录 | §7 | F2「未开始」→ ✅ 完成（链接 F2 记录）；F3「未开始」→ ✅ 完成（链接 F3 记录，calibration_facade_test 14 例、README §6.5 已存在）；补测行 → ✅ 已补齐；标题注明「2026-12-23 已全部收尾」 |

## 4. 验证

### 4.1 构建与定向测试

```text
cmake --build cmake-build-release --target libxcp_tests -j 4   → 成功（仅 gtest 既有告警）
./cmake-build-release/tests/libxcp_tests --gtest_filter='DtoEnvelopeDecoder.FirstOdtGatingMatrixCoversEveryModeAndEnvelope:MeasurementSessionCounter.TwoOdtCycleCounterAndTimestampOnlyOnFirstOdt'
  → 2 tests from 2 test suites ran, PASSED 2
./cmake-build-release/tests/libxcp_tests --gtest_filter='DtoEnvelopeDecoder.*:MeasurementSessionCounter.*'
  → 45 tests from 2 test suites ran, PASSED 45
```

### 4.2 全量回归

```text
ctest --test-dir cmake-build-release --output-on-failure -j 4
  → 100% tests passed, 0 tests failed out of 1486
    Total Test time (real) = 139.28 sec
    （1 Disabled + 2 Skipped，与改动前一致）
```

测试数 1484 → 1486，增量正是本记录的 2 个新用例（F2 = 1470、F3 = 1484 的既有计数一致）。

## 5. 行尾与改动核对

- `tests/dto_envelope_decoder_test.cpp` 原为 LF，追加内容保持 LF；
- `tests/measurement_counter_test.cpp` 原为 CRLF，追加内容用二进制模式写入并保持 CRLF（文件 CRLF 行数 == 总行数 607）；
- 方案、F1 记录两份 markdown 原为 LF，改写保持 LF；新建本记录为 LF；
- `git diff --numstat`：`tests/dto_envelope_decoder_test.cpp 437/24`、`tests/measurement_counter_test.cpp 93/0`（前者 437/24 含此前 F1 尚未提交的既有改动，本次仅追加 112 行），无整文件行尾转换；
- 未新增 `TODO/FIXME/XXX`，未改 thirdparty，未改产品代码。
