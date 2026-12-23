# XCP V1.5 批次18 F3 实施记录：标定闭环门面薄转发（C1/C2/C3）

2026-12-22 · libxcp Master · 对应方案：[XCP V1.5 测量与标定问题修复方案](XCP_V1.5_测量与标定问题修复方案_2026-12-21.md) §5（F3 = C1/C2/C3，P1）

## 1. 结论摘要

| 项 | 状态 |
|---|---|
| 方案 §5.1 门面三个薄转发（VerifyMemoryBytes / RequestCalibrationStore / SetBlockModeEnabled） | ✅ 完成 |
| 方案 §5.2 不改 `WriteMemoryBytes` 写入语义（D5） | ✅ 保持原样，一行未改 |
| 方案 §5.3 新增 `tests/calibration_facade_test.cpp` | ✅ 完成（14 例） |
| 方案 §5.4 README「标定闭环四态」小节 | ✅ 完成（README §6.5 下 `#### 标定闭环四态…`） |
| 全量回归 | ✅ 1484 项全过（较 F2 末的 1470 项 +14） |

## 2. 改动清单

### 2.1 核心库

| 文件 | 改动 |
|---|---|
| `include/libxcp/xcp_master.hpp` | 头部加 `#include <chrono>`；在 `WriteMemoryBytes` 声明之后新增「标定闭环（批次 F3，C1/C2/C3）」段：三个带完整中文 Doxygen 的声明 `VerifyMemoryBytes(Address, AddressExtension, BytesView)`、`RequestCalibrationStore(std::chrono::milliseconds)`、`SetBlockModeEnabled(bool)`（声明位于 :361-413 附近） |
| `src/xcp_master.cpp` | 三个定义（约 :718-732），均为**零策略薄转发**：直接调 `m_memory_access_` 的同名方法并原样返回，不吞异常、不包装、不加兜底逻辑 |

实现体（原文）：

```cpp
CalibrationVerificationResult XcpMaster::VerifyMemoryBytes(
    Address address, AddressExtension extension, BytesView expected) {
    return m_memory_access_->VerifyBytes(address, extension, expected);
}

CalibrationStoreResult XcpMaster::RequestCalibrationStore(
    std::chrono::milliseconds completion_timeout) {
    return m_memory_access_->RequestCalibrationStore(completion_timeout);
}

void XcpMaster::SetBlockModeEnabled(bool enabled) {
    m_memory_access_->SetBlockModeEnabled(enabled);
}
```

`WriteMemoryBytes`（`src/xcp_master.cpp:713-718`）未改：仍只委托 `WriteBytes`。
「写成功 ≠ 校验一致 ≠ ECU 活动页生效 ≠ 断电保持」的四态链由调用方显式确认（D5）。

### 2.2 文档（C3）

`README.md` §6.5「标定与校验和」末尾新增 `#### 标定闭环四态：写响应 → 读回一致 → 活动页生效 → 断电保持`：
四态表格、可编译样例（`VerifyMemoryBytes` 的 Match/Mismatch/Indeterminate 分支、
`RequestCalibrationStore` 的 Pending/Unknown 分支、`GetCalPage` 活动页确认）以及
三条要点（块模式不改变四态；`SET_SEGMENT_FREEZE` 只冻结保存涉及的段；位修改/复制页
响应丢失不得盲目重放、Unknown 时不得重发 `SET_REQUEST`）。

## 3. 测试：`tests/calibration_facade_test.cpp`（14 例）

### 3.1 夹具

- `BlockSlave` 及 `BytesOf`/`ConnectResponse`/`CommModeInfoResponse`/`GetStatusResponse`/
  `Err`/`ParseAddressAt4`/`ParseU32At4` 复制自 `tests/calibration_block_test.cpp` 的
  **匿名命名空间**（该文件没有导出夹具；新文件只读复用，不修改原测试文件）。
- `FacadeRig`：`MockTransport` + `BlockSlave` → `XcpMaster::Connect()`（门面路径）。
- `DirectRig`：同脚本 Slave → `CommandExecutor` + `Session` + `MemoryAccess`，建立
  `CONNECT → GET_COMM_MODE_INFO` 与 `XcpMaster::Connect` 对齐（直调路径）。
- 两个 rig 都带 `std::set<CommandCode> silent`：命中即**不应答**（返回空 Bytes → 超时），
  用来制造「读回通信失败」与「观察期通信失败」。`CommandTimeouts{40ms,40ms,1}` 使
  超时用例在 ~180ms 内收敛。
- 断言口径：`ExpectSameVerification` 对 status/method/checksum_type/slave_checksum/
  local_checksum **逐字段**比较门面与直调；`ExpectSameStore` 比较 status 与
  request_accepted（polls 依赖轮询时点，不逐值比较，只断言 ≥1 或 ==0）。

### 3.2 用例与断言

| 用例 | 断言 |
|---|---|
| `VerifyForwardsSlaveChecksumLikeMemoryAccess` | BUILD_CHECKSUM 命中 → Match/SlaveChecksum，与直调逐字段一致；`Upload == 0`（未退读回） |
| `VerifyFallsBackToReadbackLikeMemoryAccess` | Slave 报 CRC_32（本地不可复现）→ 自动降级 Readback，Match，`checksum_type == nullopt`，与直调一致 |
| `VerifyReportsMismatchLikeMemoryAccess` | 期望字节改 1 字节 → Mismatch，与直调一致 |
| `VerifyReturnsIndeterminateWhenReadbackFails` | `RejectBuildChecksum()` + UPLOAD/SHORT_UPLOAD 全部丢包 → Indeterminate / method=Readback，不抛异常，与直调一致 |
| `StoreReportsCompletedLikeMemoryAccess` | `clears_after=1` → Completed，request_accepted=true，polls≥1，`SET_REQUEST == 1` |
| `StoreReportsPendingWhileStatusBitStaysSet` | `clears_after=-1`、观察 80ms → Pending，request_accepted=true，polls≥1，`SET_REQUEST == 1` |
| `StoreIsUnknownOnObservationFailureAndDoesNotResend` | SET_REQUEST 正常、其后 GET_STATUS 全部丢包 → Unknown，request_accepted=true，polls==0，**`SET_REQUEST == 1`（未重发）**，与直调一致 |
| `StoreRaisesUnsupportedFeatureWithoutFallback` | Slave 回 ERR_CMD_UNKNOWN → 门面与直调都抛 `XcpException`，`Category()==UnsupportedFeature`，`SET_REQUEST == 1`（不重试、无替代命令） |
| `BlockModeDisabledByDefaultUsesChunkedDownload` | 不开启 → `DownloadNext == 0`、有 Download，落盘数据逐字节等于写入数据 |
| `BlockModeEnabledUsesDownloadBlockSequence` | `SetBlockModeEnabled(true)` + 能力齐备 → `Download == 2`、`DownloadNext == 6`，SizeFields == {56,42,28,14,44,30,16,2}（MAX_CTO=16/AG=BYTE 每帧 14 元素、MAX_BS=4 每块 56），落盘数据一致 |
| `BlockModeEnabledFallsBackWhenNotNegotiated` | `master_block_mode=false` 时即便开启 → `DownloadNext == 0`（退回逐帧 DOWNLOAD） |
| `VerifyRejectsEmptyExpected` | 空 expected → 门面抛 InvalidArgument（分类断言），直调同样抛 |
| `VerifyRejectsNonAlignedLength` | AG=Word + 3 字节 → 门面抛 InvalidArgument，直调同样抛 |
| `StoreRejectsZeroTimeout` | `completion_timeout == 0ms` → 门面抛 InvalidArgument，直调同样抛 |

### 3.3 落地中的取舍

- **测试夹具复制而非重构**：`calibration_block_test.cpp` 的辅助符号在匿名命名空间内，
  不能被别的 TU 复用；按「不要重构已完成代码」的约束，选择在新文件里原样复制该段夹具，
  未改动原测试文件。
- **分类断言而非只 `EXPECT_THROW`**：InvalidArgument / UnsupportedFeature 三例改为
  `try/catch` 断言 `XcpException::Category()`，避免「抛的是别的错也被算过」。
- 新文件为 CRLF（与 `tests/calibration_block_test.cpp` 一致），`tests/CMakeLists.txt`
  为 LF，仅插入 `calibration_facade_test.cpp` 一行。

## 4. 验证

```bash
cmake --build cmake-build-release -j 8                 # 增量构建，Ok
./cmake-build-release/tests/libxcp_tests --gtest_filter='CalibrationFacadeTest.*'
# [  PASSED  ] 14 tests.  (537 ms total)
ctest --test-dir cmake-build-release -j 8 --output-on-failure
# 100% tests passed, 0 tests failed out of 1484
# Total Test time (real) = 95.24 sec
```

- 新文件行宽检查：`awk 'length($0)>180'` 无输出。
- `git diff --stat`：`include/libxcp/xcp_master.hpp`、`src/xcp_master.cpp`、
  `tests/CMakeLists.txt`、`README.md` 均为正常增量，无整文件改写；`tests/calibration_facade_test.cpp` 为新增未跟踪文件。
  （README/ xcp_master.hpp 的 diff 同时含前序 F1/F2 批次改动。）

## 5. 过程记录：文档/测试自纠（复核时发现）

- README §6.5 初稿写了「写入路径会回读」，与实现不符：`WriteMemoryBytes` 只委托
  `WriteBytes`，`grep VerifyBytes` 在 `src/memory_access.cpp` / `src/xcp_master.cpp`
  只有定义与新门面转发，没有任何写入路径上的调用。已改为「写入路径**不回读**——写成功
  只表示 Slave 收下了字节，要确认值一致请显式调用 `VerifyMemoryBytes`」，与 D5 一致。
- `tests/calibration_facade_test.cpp` 的不可复现算法最初写数字 `0x04U`（= `Add22`）
  而注释说的是 CRC_32；改为 `static_cast<std::uint8_t>(CalibrationChecksumType::Crc32)`
  （= `0x09`，与既有 `tests/calibration_block_test.cpp:767` 同口径）。改后重建、
  重跑 14 例全过，再跑最终全量回归。

## 6. 遗留与边界

- 四态链的「ECU 活动页生效」「断电保持」仍属调用方/台架确认范围：库内只提供
  `VerifyMemoryBytes` / `RequestCalibrationStore`，不自动推进。
- 「写后自动回读」等仍属方案 §10 明确不做项。
- 门面无额外约定：校验是否成功、是否重试由调用方决定；`Indeterminate` 与 `Unknown`
  不得判成功，也不得据此盲目重放。
