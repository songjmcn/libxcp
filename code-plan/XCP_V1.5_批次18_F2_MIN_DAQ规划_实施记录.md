# XCP V1.5 批次18 F2 实施记录：非零 MIN_DAQ 的高层规划

2026-12-22 · libxcp Master · 对应方案：[XCP V1.5 测量与标定问题修复方案](XCP_V1.5_测量与标定问题修复方案_2026-12-21.md) §4（F2 = M3，P1）

## 1. 结论摘要

| 项 | 状态 |
|---|---|
| 方案 §4.1 Prepare 取证 MIN_DAQ | ✅ 完成 |
| 方案 §4.2 规划器 `min_daq` 尾参 | ✅ 完成 |
| 方案 §4.3 Absolute 门槛（D4-A） | ✅ 完成 |
| 方案 §4.4 `xcp_master.hpp` 过时注释同步 | ✅ 完成 |
| 方案 §4.5 新增 `tests/measurement_min_daq_test.cpp` | ✅ 完成（7 例，含实施中发现的新缺陷 1 处，见 §4） |
| README 补 §5.2「非零 MIN_DAQ 的列表编号」 | ✅ 完成 |
| 全量回归 | ✅ 1470 项全过（较 F1 末的 1463 项 +7） |

## 2. 缺陷与修复

**M3**：`MeasurementPlanner::Build()` 里 `daq_list_counter` 从 0 起始，规划出的列表号恒为
`0..N-1`；而 `XcpMaster::ConfigureDaqListsDynamic()` 按规范校验编号必须落在
`[MIN_DAQ, MIN_DAQ+n-1]`（方案 §1 证据 5：`src/xcp_master.cpp:1153-1170`）。
两者只在 `MIN_DAQ == 0` 时才对得上，因此凡 `MIN_DAQ > 0` 的从站，高层
`MeasurementSession::Prepare()` 必然抛 `InvalidArgument`，且底层错误文案只说
「编号须连续」，掩盖了「起点本该是 MIN_DAQ」这一真实原因。

## 3. 改动清单

### 3.1 核心库

| 文件 | 改动 |
|---|---|
| `include/libxcp/measurement/measurement_planner.hpp` | 构造函数追加尾参 `std::uint16_t min_daq = 0`（默认 0 保持既有调用方与测试不变）；新增成员 `std::uint16_t m_min_daq_{0}` |
| `src/measurement/measurement_planner.cpp` | 构造签名与初始化列表接 `min_daq`；装箱段 `daq_list_counter` 初值 `0 → m_min_daq_`；注释改为「序号从 MIN_DAQ..MIN_DAQ+N-1」 |
| `src/measurement/measurement_session.cpp` | Prepare 在 planner 构造前 `QueryDaqProcessorInfo()` 取证 `min_daq`（未取证按 0）并存入 `m_min_daq_`，作为尾参传给规划器；Absolute 门槛 `daq_list != 0` → `!= min_daq`，错误文案带实际值；Start 的 `StartDaqList(0U)` → `StartDaqList(m_routes_.front().first)`（见 §4） |
| `include/libxcp/measurement/measurement_session.hpp` | 新增 `std::uint16_t m_min_daq_{0}` |
| `include/libxcp/xcp_master.hpp` | `ConfigureDaqListsDynamic` 注释「必须严格等于下标 0..N-1」→「连续的 `[MIN_DAQ, MIN_DAQ+n-1]`」 |

### 3.2 测试

新增 `tests/measurement_min_daq_test.cpp`（已注册进 `tests/CMakeLists.txt`），
含 `MinDaqDb`（内存库）/ `MinDaqSlave`（脚本化从站，可配 `processor_supported`、
`properties`、`max_daq`、`max_event`、`min_daq`、`key_byte`、`first_pid`、
`mode_byte`，并记录 `set_mode_lists` / `start_stop_lists` 便于断言真实下发值）/
`MinDaqRig`（db → session → master 绑定夹具）。

| 用例 | 断言 |
|---|---|
| `MeasurementPlannerMinDaq.NumbersListsFromMinDaq` | min_daq=2 时两列表编号为 2/3，`routes.daq_list` 同步 |
| `MeasurementPlannerMinDaq.DefaultZeroKeepsLegacyNumbering` | 不传 min_daq 时仍为 0/1（回归保护） |
| `MeasurementPlannerMinDaq.MinDaqDoesNotChangePacking` | 只挪编号：ODT 数、`payload_offset`、`size` 与 min_daq=0 时逐字段一致 |
| `MeasurementSessionMinDaq.PlansListsFromNonZeroMinDaq` | Prepare 成功（此前必然失败）；`SET_DAQ_LIST_MODE` 实际下发 2/3；取证命令确实发出 |
| `MeasurementSessionMinDaq.AbsoluteSingleListAtMinDaqAccepted` | Absolute + 单列表编号 2 可 Prepare **且可 Start**，`START_STOP_DAQ_LIST` 打的是列表 2 |
| `MeasurementSessionMinDaq.UnknownProcessorFallsBackToZeroAndRejectsDynamic` | 取证得 `CMD_UNKNOWN` → 按 0 保守；动态能力门仍以 `UnsupportedFeature` 明确拒绝 |
| `MeasurementSessionMinDaq.ZeroMinDaqRegressionMatchesPlan` | min_daq=0 时实际下发 0/1 |

## 4. 实施中发现的新缺陷（方案未列，属 M3 同类）

`src/measurement/measurement_session.cpp:447` 的 Absolute 启动路径写死列表号：

```cpp
m_first_pid_ = m_master_->StartDaqList(0U);   // 改前
```

Absolute 模式只允许单列表（D4），但该列表的编号现在可以是 `MIN_DAQ`（示例代码里为 2）。
写死 0 会去启动一个**从未配置过**的列表，Slave 侧要么回错、要么起不来却毫无测量。
已改为取规划结果 `m_routes_.front().first`——不引入新状态，也不需再读 `m_min_daq_`。

该缺陷由 `AbsoluteSingleListAtMinDaqAccepted` 的 Start 段捕获（`start_stop_lists` 断言），
若只做 Prepare 断言则完全看不出来。

## 5. 语义与开销

- `Prepare()` 多一次 `GET_DAQ_PROCESSOR_INFO` 往返（可选命令，`CMD_UNKNOWN` 被吞成
  `nullopt`）。方案 §4.1 已接受该开销；未改 `QueryDaqProcessorInfo` 的「不缓存」契约，
  以免动到共享取证路径。
- `min_daq = 0` 的既有路径行为不变：编号 0/1、装箱结果逐字节一致（两条回归用例守着）。
- 编号仍由调用方在 `ConfigureDaqListsDynamic` 里显式给出，本库**不重排**——重排会让
  调用方手里的编号失效。README §5.2 已写明。

## 6. 回归结果

```
ctest --test-dir cmake-build-release
  100% tests passed, 0 tests failed out of 1470
  Total Test time (real) = 414.39 sec
```

较 F1 末的 1463 项增加 7 项（本批次新增用例数），无改动导致既有用例失败。

未运行项（均非本批次引入）：

- `TcpStreamDecoderFinish.HeaderOnlyIsTruncated`（Disabled）
- `AgIntegration/XcpMasterAgTest.ByteApiRequiresMultipleOfAg/2-byte`（Skipped）
- `XcpliteProtocolTest.ReadOutOfRangeAddressIsRejected`（Skipped）——该用例在
  `tests/xcplite_protocol_test.cpp:299` 视真实 Slave 行为**运行时**跳过：Slave 若对
  极端地址返回成功响应就 `GTEST_SKIP`，因此它会随实现策略时跳时不跳，与本批次改动无关。

## 7. 过程记录：又一次踩到 CRLF 坑

本批次三个被改文件（`src/measurement/measurement_session.cpp`、
`src/measurement/measurement_planner.cpp`、`include/libxcp/measurement/measurement_planner.hpp`）
在仓库里是 **CRLF**，而 Python 打补丁时用 `io.open(p, encoding='utf-8')` 读（通用换行把
`\r\n` 折成 `\n`）再写回，会把整文件改成 LF，diff 立刻膨胀成整文件改写
（`measurement_session.cpp` 从 54 行真实改动变成 1690 行）。

修复方式与 F1 相同：`io.open(p,'rb')` 二进制读 → `replace(b'\n', b'\r\n')` → 二进制写。
**判断依据不能靠记忆**，用 `git show HEAD:<file> | grep -c $'\r$'` 比对 HEAD 的行尾风格，
改完再跑一遍 `git diff --stat` 确认 diff 行数与真实改动量相符。

已复核：`README.md`（653 行全 CRLF）、`xcp_master.hpp`、`measurement_session.hpp` 均
保持 CRLF；`src/daq/*`、`tests/*.cpp`、`thirdparty/a2l-sdk/*` 保持 LF。CRLF 恢复后
重新全量编译并跑回归，1470 项仍全过。
