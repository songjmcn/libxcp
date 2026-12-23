# XCP V1.5 批次18 F1 实施记录：DTO CTR/TS 首 ODT 门控

2026-12-22 · libxcp Master · 对应方案：[XCP V1.5 测量与标定问题修复方案](XCP_V1.5_测量与标定问题修复方案_2026-12-21.md) §3（F1 = M1 + M2，P0）

## 1. 结论摘要

| 项 | 状态 |
|---|---|
| 方案 §3.1 布局类型 | ✅ 完成 |
| 方案 §3.2 解码器 | ✅ 完成（含 2 处经批准的偏离，见 §5） |
| 方案 §3.3 会话 | ✅ 完成 |
| 方案 §3.4 语义后果入档 | ✅ 完成（本记录 §6 + README §5.1） |
| 方案 §3.5 既有 5 例更新 | ✅ 完成 |
| 方案 §3.5 新增 6 类测试 | ✅ 6/6 完成（2026-12-23 补齐 §3.5-1 全矩阵与 §3.5-5 会话级多 ODT，见 §4.2） |
| 方案 §9 黄金基准核对 | ✅ 完成（golden_basic 增加第 2 个 ODT） |
| 全量回归 | ✅ libxcp_tests 988 passed / A2lGolden 52 passed，0 failed |

## 2. 缺陷与修复

**M1（CTR 逐帧）**：`src/daq/dto_envelope_decoder.cpp` 中 RelativeWordAligned 的
`merged_counter_offset` 与其余模式的尾随 CTR 都只看 `counter_enabled`，没有首 ODT 条件。
结果非首 ODT 帧的 FILL/净荷首字节被当作计数器消费，净荷整体错位并产生伪缺口。

**M2（TS 默认每帧且排除 Absolute）**：`ts_present` 要求
`timestamp_relative_first_only == true && identification_field_type != Absolute && odt != first_odt`，
即默认不生效，且对 Absolute 模式永不生效。规范 L2534 无 Absolute 例外。

## 3. 改动清单

### 3.1 核心库

| 文件 | 改动 |
|---|---|
| `include/libxcp/daq/dto_envelope_types.hpp` | 新增 `counter_first_odt_only = true`；`timestamp_relative_first_only` 默认 `false → true`，Doxygen 说明扩展至 Absolute（字段名保留，避免破坏公开 API） |
| `include/libxcp/daq/dto_envelope_decoder.hpp` | 类注释补充两字段的规范依据 |
| `src/daq/dto_envelope_decoder.cpp` | 新增 `is_first_odt` / `counter_present` / `ts_present` 三处计算；对齐模式 `if (counter_present) merged_counter_offset = 1U;`；尾随 CTR 改 `else if (counter_present)`；`ts_present` 去掉 Absolute 排除项 |
| `include/libxcp/measurement/measurement_session.hpp` | `m_timestamp_first_odt_only_{false → true}`；`SetTimestampFirstOdtOnly` Doxygen 改写 |
| `src/measurement/measurement_session.cpp` | setter 注释、WorkerLoop 布局注释同步；计数统计注释同步（逻辑无需改，`counter.has_value()` 自适应） |

### 3.2 A2L 桥接层（`thirdparty/a2l-sdk/a2lbridge`，AGENTS.md 允许修改）

桥接层是同一协议缺陷的第二套实现（`EnvelopeExtraBytes` 同样逐帧计算 CTR/TS），
`A2lGoldenTest.DtoEnvelopeMatrix` 直接调用 `IDaqLayout::Decode`，故必须同步修复。

| 文件 | 改动 |
|---|---|
| `include/libxcp/a2l/daq_layout.hpp` | 新增 `counter_first_odt_only = true`、`timestamp_first_odt_only = true` |
| `src/daq_layout_impl.cpp` | `EnvelopeExtraBytes(frame, is_first_odt)` 按首 ODT 门控；新增 `IsFirstOdtFrame(frame, pid, list)`；Decode 用**本帧实际命中的列表**的 `FIRST_PID` 判首 ODT；补 `<cstddef>`/`<cstdint>` |

### 3.3 测试与样本

| 文件 | 改动 |
|---|---|
| `tests/dto_envelope_decoder_test.cpp` | 既有 5 例改为首 ODT 口径；新增 10 个用例（8 个门控 + 2 个 P1-3 拆分验证） |
| `tests/a2l_golden_test.cpp` | `MakeEnvelope` 重写为按规范字段顺序拼帧（识别字段 → CTR → TS → FIRST_ODT）；矩阵用例只对 Absolute 模式解码；首 ODT 门控正负例重写 |
| `tests/a2l_gen/gen_a2l.py` | DAQ_LIST 支持 `odts` 数组（多 ODT），保留旧 `odt_number`+`entries` 单 ODT 写法；`build_expected` 同步兼容 |
| `tests/a2l_gen/golden_spec_multi_odt.json` | **新增**独立 fixture：DAQ_LIST 1 声明 `max_odt: 2` + 两个 ODT（ODT 1/2 条目相同），`FIRST_PID` 1 → 路由 PID 1（首）/ 2（非首） |

## 4. 测试

### 4.1 新增用例（`tests/dto_envelope_decoder_test.cpp`）

| 用例 | 覆盖方案条目 |
|---|---|
| `CounterOnlyOnFirstOdtRelativeByte` | §3.5-2 M1 最小判别例 |
| `CounterFirstOdtEscapeHatchKeepsLegacyPerFrame` | §3.5-4 legacy 逃生门 |
| `TimestampOnlyOnFirstOdtRelativeWord` | §3.5-1 相对模式 TS |
| `TimestampFirstOdtAppliesToAbsoluteMode` | §3.5-6 Absolute 首 ODT |
| `AlignedFillOnNonFirstOdtIsNotCounter` | §3.5-3 对齐模式 FILL 不读作 CTR |
| `CounterAndTimestampBothOnlyOnFirstOdt` | §3.5-1 CTR+TS 同时 |
| `LegacyPerFrameTimestampAndCounterEscapeHatch` | §3.5-4 |
| `NonByteTimestampRejectedEvenOnNonFirstOdt` | §3.5-1 附带：非法布局不静默降级 |
| `FirstOdtJudgedByFirstPidNotByFirstOdt` | P1-3 拆分回归：`first_odt=0x10` 而 `first_pid=0x20` 时，PID 0x10 **不得**被判为首 ODT |
| `AbsoluteWithoutFirstPidFollowsSpecDefaultNotPerFrame` | P1-3：`first_pid` 未取证时按规范默认（非首 ODT），不静默放宽成逐帧 |

### 4.2 后续补测（2026-12-23 已补齐）

- **§3.5-1 完整四模式矩阵**：2026-12-23 补入 `tests/dto_envelope_decoder_test.cpp`
  的 `DtoEnvelopeDecoder.FirstOdtGatingMatrixCoversEveryModeAndEnvelope`：
  4 种识别模式 × {仅 CTR、仅时间戳、两者} × {首 ODT、非首 ODT}，共 **24 格**
  （原记录写的「12 格」为笔误，按 4×3×2 应为 24 格）。逐格断言
  counter/raw_timestamp 的有无、identity 的 ODT/DAQ 号与净荷逐字节一致；
  Absolute 用 `first_pid=0x20` 构首 ODT，RelativeWordAligned 的 FILL 槽位在首帧
  放 CTR（0x5A）、非首帧放 0xAA。
- **§3.5-5 会话级多 ODT**：2026-12-23 补入 `tests/measurement_counter_test.cpp`
  的 `MeasurementSessionCounter.TwoOdtCycleCounterAndTimestampOnlyOnFirstOdt`
  与辅助 `MakeBareFrame`：同一 DAQ List 规划 2 个 ODT（EngineSpeed 4B 装 ODT0，
  EngineVolume 245B 装 ODT1；MAX_DTO=256、识别字段 3B、TS 4B、CTR 1B → 可用
  248B），两个周期各下发首 ODT（CTR+TS）与非首 ODT（无 CTR/TS）帧。断言路由命中、
  非首 ODT `counter=nullopt`、`timestamp_valid=false`、样本净荷未被错切，且统计
  `counter_gaps=0`、`counter_lost=0`、`decode_errors=0`。
- 两项补测后全量回归 1486 项 100% 通过（`ctest --test-dir cmake-build-release`）。
  记录见 [补测与状态回填实施记录](XCP_V1.5_批次18_F1补测与状态回填_实施记录.md)。

### 4.3 黄金基准（方案 §9 强制项）

`golden_basic.a2l` 原先只有 1 个 ODT（`MAX_ODT 1`），**无法构造非首 ODT**，
导致原门控用例用 `pid=1` 拼出来的帧其实仍是首 ODT，断言前提错误、并在后续分支
抛 `std::bad_variant_access` 使整个测试进程终止。

修复路径（含一次失败尝试）：最初直接把 `golden_basic` 的 spec 改成 2 个 ODT，
结果 `A2lSmoke` 的两条无关断言连带失败——
`a2l_smoke_test.cpp:296 list.odts.size() == 1` 与
`:358 packed.Value() == 3`（`PackedByteSize` 会把**所有** ODT 的条目累加，
2 个 ODT 时变成 6）。这说明 `golden_basic` 被按「单 ODT」契约固定。

最终做法：**回滚 `golden_basic`，新增独立 fixture `golden_multi_odt.a2l`**，
门控用例改用它，互不影响。

测试改为三向断言：

| 帧 | 期望 |
|---|---|
| PID 1（首 ODT）+ CTR + TS16 | 正常解出 2 样本 |
| PID 2（非首 ODT）+ CTR + TS16（旧逐帧拼法） | `InvalidLayout` 整帧拒绝 |
| PID 2（非首 ODT）不带 CTR/TS | 正常解出 2 样本 |

只测拒绝不足以证明门控生效，三向同时成立才排除「因别的原因被拒」。

### 4.4 回归结果

```
ctest --test-dir cmake-build-release --output-on-failure
  → 100% tests passed, 0 tests failed out of 1463
     （2 项未运行：1 Disabled + 1 Skipped，均为既有状态）

./cmake-build-release/tests/libxcp_tests   →  [ PASSED ] 988 tests（1 skipped，1 disabled）
./cmake-build-release/tests/A2lGolden      →  [ PASSED ]  52 tests（1 skipped: Utf16LeBomExploratory）
./cmake-build-release/tests/A2lSmoke       →  111 checks, 0 failures
```

`libxcp_tests` 中 988 例包含 F1 新增 8 例且无回归；A2lGolden 修复前为失败 + 进程终止。

## 5. 偏离方案之处（均已在评审中申报）

1. **时间戳位宽校验外提**：方案 §3.2 称“位宽合法性校验不变”，实际将其从
   `if (ts_present)` 内提到 `if (frame_layout.timestamp_enabled)` 外层。原因：若
   放在 `ts_present` 内，非首 ODT 帧会**静默通过**非法布局，违反 B-8 不静默降级。
   属方案未预见的必要修正，已回写方案 §6 变更清单。
2. **首 ODT 判定改用独立 `first_pid` 字段**（原 P1-3，用户 m01623 决策「分开，
   增加新的字段」）：方案 §3.2 原写 `dto[0] == frame_layout.first_odt`，而该字段
   同时承担 ODT 号换算基准。已拆为两个字段：
   - `first_odt`：**仅** ODT 号换算（`identity.odt = first_odt + 相对号`）；
   - `first_pid`（`std::optional<uint8_t>`）：**仅** 首 ODT 判定。

   未取证（`nullopt`）时 Absolute 模式按规范默认视为非首 ODT，不静默放宽。
3. **字段改名 `timestamp_relative_first_only` → `timestamp_first_odt_only`**
   （原 P1-4，用户 m01623 决策「libxcp 侧和 a2lbridge 保持一致」）：两套解码实现
   已同名，消除口径分歧隐患。属**公开头文件的破坏性改名**，同步修改了 8 个文件
   （2 个公开头、2 个实现、3 个测试、README）。

## 6. 语义后果（调用方须知，同 README §5.1）

- `MeasurementFrame.counter` 仅在首 ODT 帧有值；非首 ODT 帧 `nullopt`，
  `counter_lost_before == 0`，不参与缺口统计。
- 计数连续性每采样周期推进一次；prescaler > 1 时步进未取证，不做补偿、不猜测。
- 非首 ODT 帧 `raw_timestamp == nullopt`、样本 `timestamp_valid == false`。
- 规划器容量预算不变：非对齐模式仍为 CTR 预留 1 字节（MAX_DTO 按最坏帧计算）。

## 7. 遗留项（2026-12-23 已全部收尾）

| 项 | 说明 |
|---|---|
| 方案 §4 F2（M3 MIN_DAQ） | ✅ **已完成**（2026-12-22），见 [F2 实施记录](XCP_V1.5_批次18_F2_MIN_DAQ规划_实施记录.md)；全量回归 1470 项全过 |
| 方案 §5 F3（C1/C2/C3 标定闭环） | ✅ **已完成**（2026-12-22），见 [F3 实施记录](XCP_V1.5_批次18_F3_标定闭环_实施记录.md)；全量回归 1484 项全过；新增 `tests/calibration_facade_test.cpp` 14 例与 README §6.5「标定闭环四态」 |
| 首 ODT 四模式全矩阵测试、会话级多 ODT 测试 | ✅ **已补齐**（2026-12-23），见 §4.2 |

