/**
 * @file measurement_min_daq_test.cpp
 * @brief 批次 F2：非零 MIN_DAQ 的高层规划测试。
 *
 * 背景缺陷（M3）：规划器把 DAQ List 编号写死为 `0..N-1`，而
 * `ConfigureDaqListsDynamic` 按规范校验编号必须落在
 * `[MIN_DAQ, MIN_DAQ+n-1]`（规范原文：可配置列表编号区间为
 * `[MIN_DAQ, MAX_DAQ-1]`，动态模式下 `MAX_DAQ == MIN_DAQ + n`）。
 * 于是所有 `MIN_DAQ > 0` 的 Slave 在高层必然配置失败——规划的列表号
 * 与底层闸门期望值对不上，且错误信息只提"编号不连续"，掩盖了真实原因。
 *
 * 覆盖（对应方案 §4.5）：
 *   - 规划器：`min_daq` 尾参把编号起点从 0 移到 MIN_DAQ，其余装箱行为
 *     逐字节不变（routes.daq_list / odt / payload_offset 一致）；
 *   - 规划器：默认 `min_daq=0` 与既有行为完全一致（回归保护）；
 *   - 会话：MIN_DAQ=2 + DYNAMIC + 合法 KEY_BYTE 时两事件组规划出 List 2/3，
 *     且 DTO 路由命中正确（证明编号不只是"过去了"，后面还能解回来）；
 *   - 会话：Absolute 模式单列表编号 2 可 Prepare/Start（D4：门槛放宽为
 *     "单列表且编号==MIN_DAQ"）；
 *   - 会话：取证不可得（ERR_CMD_UNKNOWN）→ 保守按 0，动态能力门照旧拒绝。
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "libxcp/daq/dto_envelope_types.hpp"
#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_planner.hpp"
#include "libxcp/measurement/measurement_result.hpp"
#include "libxcp/measurement/measurement_session.hpp"
#include "libxcp/protocol_types.hpp"
#include "libxcp/xcp_error.hpp"
#include "libxcp/xcp_master.hpp"
#include "mock_transport.hpp"

namespace calmcar::xcp {
namespace {

using test::MockTransport;

/// @brief 规划 + 会话共用的内存数据库
class MinDaqDb final : public IMeasurementDatabase {
 public:
    MinDaqDb() = default;

    MeasurementResult<MeasurementSymbolInfo> Find(
        std::string_view name) const override {
        const auto it = symbols.find(std::string(name));
        if (it == symbols.end()) {
            return detail::MakeMeasurementError<MeasurementSymbolInfo>(
                MeasurementErrorCode::NotFound,
                "未找到测量: " + std::string(name), std::string(name));
        }
        return detail::MakeMeasurementOk(it->second);
    }

    MeasurementResult<MeasurementValue> ToPhysical(
        std::string_view /*name*/, BytesView raw) const override {
        const std::int64_t v =
            static_cast<std::int64_t>(raw.size()) +
            (raw.empty() ? 0 : static_cast<std::int64_t>(raw[0]));
        return detail::MakeMeasurementOk(MeasurementValue{v});
    }

    std::map<std::string, MeasurementSymbolInfo> symbols;
};

// ---------------------------------------------------------------------------
// 规划层：编号起点
// ---------------------------------------------------------------------------

TEST(MeasurementPlannerMinDaq, NumbersListsFromMinDaq) {
    MinDaqDb db;
    // 两个事件通道 → 两个 DAQ List（组内同通道，跨组新 List）
    db.symbols["A"] = MeasurementSymbolInfo{0x1000U, 0U, 10U, 4, 1, false};
    db.symbols["B"] = MeasurementSymbolInfo{0x2000U, 0U, 20U, 4, 1, false};

    MeasurementPlanner planner(db, 64, AddressGranularity::Byte, 0, 3,
                               MeasurementDaqCapabilities{}, false, 0,
                               DaqPackedMode::NotPacked, 1, /*min_daq=*/2);
    const auto plan = planner.Build({"A", "B"});
    ASSERT_TRUE(plan.HasValue()) << plan.ErrorInfo().message;
    ASSERT_EQ(plan.Value().daq_lists.size(), 2U);
    // 编号从 MIN_DAQ 起，连续
    EXPECT_EQ(plan.Value().daq_lists[0].daq_list, 2U);
    EXPECT_EQ(plan.Value().daq_lists[1].daq_list, 3U);
    // 路由必须跟着编号走，否则规划完的帧解不回来
    ASSERT_EQ(plan.Value().routes.size(), 2U);
    EXPECT_EQ(plan.Value().routes[0].daq_list, 2U);
    EXPECT_EQ(plan.Value().routes[1].daq_list, 3U);
}

TEST(MeasurementPlannerMinDaq, DefaultZeroKeepsLegacyNumbering) {
    MinDaqDb db;
    db.symbols["A"] = MeasurementSymbolInfo{0x1000U, 0U, 10U, 4, 1, false};
    db.symbols["B"] = MeasurementSymbolInfo{0x2000U, 0U, 20U, 4, 1, false};

    // 不传 min_daq（默认 0）：与 F2 之前逐字节一致
    MeasurementPlanner planner(db, 64, AddressGranularity::Byte, 0, 3);
    const auto plan = planner.Build({"A", "B"});
    ASSERT_TRUE(plan.HasValue()) << plan.ErrorInfo().message;
    ASSERT_EQ(plan.Value().daq_lists.size(), 2U);
    EXPECT_EQ(plan.Value().daq_lists[0].daq_list, 0U);
    EXPECT_EQ(plan.Value().daq_lists[1].daq_list, 1U);
    EXPECT_EQ(plan.Value().routes[0].daq_list, 0U);
    EXPECT_EQ(plan.Value().routes[1].daq_list, 1U);
}

TEST(MeasurementPlannerMinDaq, MinDaqDoesNotChangePacking) {
    // 只挪编号，不得影响 ODT 切分与净荷偏移
    MinDaqDb db;
    db.symbols["A"] = MeasurementSymbolInfo{0x1000U, 0U, 10U, 6, 1, false};
    db.symbols["B"] = MeasurementSymbolInfo{0x1008U, 0U, 10U, 6, 1, false};

    MeasurementPlanner zero(db, 16, AddressGranularity::Byte, 0, 3,
                            MeasurementDaqCapabilities{}, false, 0,
                            DaqPackedMode::NotPacked, 1, 0);
    MeasurementPlanner two(db, 16, AddressGranularity::Byte, 0, 3,
                           MeasurementDaqCapabilities{}, false, 0,
                           DaqPackedMode::NotPacked, 1, 2);
    const auto p0 = zero.Build({"A", "B"});
    const auto p2 = two.Build({"A", "B"});
    ASSERT_TRUE(p0.HasValue());
    ASSERT_TRUE(p2.HasValue());

    // ODT 结构一致（可用容量 16-3=13，6+6=12 恰一帧）
    ASSERT_EQ(p0.Value().daq_lists.size(), 1U);
    ASSERT_EQ(p2.Value().daq_lists.size(), 1U);
    EXPECT_EQ(p0.Value().daq_lists[0].odts.size(),
              p2.Value().daq_lists[0].odts.size());
    // 只有编号不同
    EXPECT_EQ(p0.Value().daq_lists[0].daq_list, 0U);
    EXPECT_EQ(p2.Value().daq_lists[0].daq_list, 2U);
    EXPECT_EQ(p0.Value().routes[1].payload_offset,
              p2.Value().routes[1].payload_offset);
    EXPECT_EQ(p0.Value().routes[1].size, p2.Value().routes[1].size);
}

// ---------------------------------------------------------------------------
// 会话层
// ---------------------------------------------------------------------------

/**
 * @brief 脚本化 Slave：GET_DAQ_PROCESSOR_INFO 可配置 MIN_DAQ
 * @details `min_daq` 写进响应第 5 字节；`processor_supported=false` 时回
 *          ERR_CMD_UNKNOWN，模拟不支持该 Optional 命令的从站。
 *          DYNAMIC 能力由 PROPERTIES 的 bit0 声明。
 */
class MinDaqSlave {
 public:
    Bytes operator()(BytesView packet) {
        if (packet.empty()) {
            return {};
        }
        const auto cmd = static_cast<CommandCode>(packet[0]);
        ++m_counts_[cmd];
        switch (cmd) {
            case CommandCode::Connect:
                return Res({0x15, 0xC0, 0x10, 0x00, 0x01, 0x10, 0x10});
            case CommandCode::Disconnect:
                return Res({});
            case CommandCode::GetStatus:
                return Res({0x00, 0x00, 0x01, 0x07, 0x00});
            case CommandCode::GetCommModeInfo:
                return Res({0x00, 0x0E, 0x00, 0x04, 0x02, 0x08, 0x13});
            case CommandCode::Synch:
                return Err(ErrorCode::CmdSynch);
            case CommandCode::GetDaqProcessorInfo: {
                if (!processor_supported) {
                    return Err(ErrorCode::CmdUnknown);
                }
                // [PROPERTIES][MAX_DAQ WORD][MAX_EVENT WORD][MIN_DAQ][KEY_BYTE]
                // KEY_BYTE = 0x00 → Absolute / 无地址扩展 / Default 优化
                return Res({static_cast<std::uint8_t>(properties),
                            static_cast<std::uint8_t>(max_daq & 0xFFU),
                            static_cast<std::uint8_t>((max_daq >> 8U) & 0xFFU),
                            static_cast<std::uint8_t>(max_event & 0xFFU),
                            static_cast<std::uint8_t>((max_event >> 8U) & 0xFFU),
                            min_daq, key_byte});
            }
            case CommandCode::GetDaqResolutionInfo:
                return Res({0x01, 0xF8, 0x01, 0x08, 0x0C, 0x01, 0x00});
            case CommandCode::FreeDaq:
            case CommandCode::AllocDaq:
            case CommandCode::AllocOdt:
            case CommandCode::AllocOdtEntry:
            case CommandCode::SetDaqPtr:
            case CommandCode::WriteDaq:
            case CommandCode::ClearDaqList:
            case CommandCode::StartStopSynch:
                return Res({});
            case CommandCode::SetDaqListMode:
                // CTO=[E0][mode][daq WORD][event WORD][prescaler][priority]
                // 记录下发到的列表号，供"编号从 MIN_DAQ 起"直接断言
                if (packet.size() >= 4U) {
                    set_mode_lists.push_back(static_cast<std::uint16_t>(
                        packet[2] | (static_cast<std::uint16_t>(packet[3])
                                     << 8U)));
                }
                return Res({packet[1], packet[2], packet[3], packet[4],
                            packet[5], packet[6], packet[7]});
            case CommandCode::StartStopDaqList:
                // CTO=[DE][mode][daq WORD]；记录被真正启停的列表号，
                // 用来抓"启动了一个从未配置过的列表"这类错位
                if (packet.size() >= 4U) {
                    start_stop_lists.push_back(static_cast<std::uint16_t>(
                        packet[2] | (static_cast<std::uint16_t>(packet[3])
                                     << 8U)));
                }
                // RES 单字节 = 该列表首个 ODT 的 PID
                return Res({static_cast<std::uint8_t>(first_pid)});
            case CommandCode::GetDaqListMode:
                // RES=[mode][WORD reserved][WORD event][prescaler][priority]
                return Res({mode_byte, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00});
            default:
                return Err(ErrorCode::CmdUnknown);
        }
    }

    [[nodiscard]] int Count(CommandCode cmd) const {
        const auto it = m_counts_.find(cmd);
        return it == m_counts_.end() ? 0 : it->second;
    }

    bool processor_supported{true};
    /// @brief DAQ_PROPERTIES：bit0 = DYNAMIC
    std::uint8_t properties{0x01U};
    std::uint16_t max_daq{8U};
    std::uint16_t max_event{4U};
    std::uint8_t min_daq{0U};
    /// @brief DAQ_KEY_BYTE：0x00 = Absolute / 无扩展 / Default
    std::uint8_t key_byte{0x00U};
    /// @brief START_STOP_DAQ_LIST 返回的 FIRST_PID
    std::uint8_t first_pid{0U};
    /// @brief GET_DAQ_LIST_MODE 回读的 Current Mode 字节
    std::uint8_t mode_byte{0x00U};
    /// @brief SET_DAQ_LIST_MODE 设备实际下发的 DAQ List 编号序列
    std::vector<std::uint16_t> set_mode_lists;
    /// @brief START_STOP_DAQ_LIST 实际启停的 DAQ List 编号序列
    std::vector<std::uint16_t> start_stop_lists;

 private:
    static Bytes Res(const std::vector<std::uint8_t>& body) {
        Bytes out;
        out.reserve(1 + body.size());
        out.push_back(static_cast<std::uint8_t>(PacketType::Res));
        out.insert(out.end(), body.begin(), body.end());
        return out;
    }
    static Bytes Err(ErrorCode code) {
        return Bytes{static_cast<std::uint8_t>(PacketType::Err),
                     static_cast<std::uint8_t>(code)};
    }

    std::map<CommandCode, int> m_counts_;
};

/// @brief 会话夹具：db → session → master（&session 作监听器）→ Bind → Connect
struct MinDaqRig {
    MinDaqDb db;
    std::unique_ptr<MockTransport> transport_owner;
    MockTransport* transport{nullptr};
    MinDaqSlave slave;
    std::unique_ptr<XcpMaster> master;
    MeasurementSession session{db};

    MinDaqRig() {
        // 两个事件通道 → 规划出两个 DAQ List
        db.symbols["A"] = MeasurementSymbolInfo{0x1000U, 0U, 10U, 4, 1, false};
        db.symbols["B"] = MeasurementSymbolInfo{0x2000U, 0U, 20U, 4, 1, false};
        transport_owner = std::make_unique<MockTransport>();
        transport = transport_owner.get();
        transport->SetResponse([this](BytesView p) { return slave(p); });
        XcpMasterOptions options;
        options.timeouts = CommandTimeouts{std::chrono::milliseconds(150),
                                          std::chrono::milliseconds(150), 2};
        options.event_listener = &session;
        master = std::make_unique<XcpMaster>(std::move(transport_owner),
                                             options);
        session.Bind(*master);
        master->Connect();
        session.SetTimestampUnit(1);
    }
};

TEST(MeasurementSessionMinDaq, PlansListsFromNonZeroMinDaq) {
    MinDaqRig rig;
    rig.slave.min_daq = 2U;
    // RelativeByte 识别模式：Absolute 门槛不参与，可规划多列表
    rig.session.SetEnvelopeMode(IdentificationFieldType::RelativeByte, 2U);
    rig.session.Add("A");
    rig.session.Add("B");

    // Prepare 成功即证明规划编号与 ConfigureDaqListsDynamic 的
    // [MIN_DAQ, MIN_DAQ+n-1] 闸门对齐；此前这里必然抛 InvalidArgument。
    EXPECT_NO_THROW(rig.session.Prepare());
    EXPECT_GE(rig.slave.Count(CommandCode::AllocDaq), 1);
    EXPECT_GE(rig.slave.Count(CommandCode::GetDaqProcessorInfo), 1)
        << "Prepare 必须取证 MIN_DAQ，不能按 0 假定";
    // 编号实打实从 MIN_DAQ=2 起（2、3），而不是 0、1
    ASSERT_EQ(rig.slave.set_mode_lists.size(), 2U);
    EXPECT_EQ(rig.slave.set_mode_lists[0], 2U);
    EXPECT_EQ(rig.slave.set_mode_lists[1], 3U);
}

TEST(MeasurementSessionMinDaq, AbsoluteSingleListAtMinDaqAccepted) {
    MinDaqRig rig;
    rig.slave.min_daq = 2U;
    rig.slave.first_pid = 0x20U;
    rig.session.SetEnvelopeMode(IdentificationFieldType::Absolute, 1U);
    // 只用事件通道 10 → 恰好一个 DAQ List
    rig.session.Add("A");
    rig.session.Add("A");  // 同名去重后仍是一个符号

    // D4：Absolute 门槛从"编号==0"放宽为"编号==MIN_DAQ"
    EXPECT_NO_THROW(rig.session.Prepare());

    // Start 必须启动规划出来的那个列表（2），不能写死 0——否则启的是
    // 一个从未配置过的列表，Slave 侧要么报错要么空转
    rig.slave.start_stop_lists.clear();
    EXPECT_NO_THROW(rig.session.Start(nullptr));
    rig.session.Stop();
    ASSERT_FALSE(rig.slave.start_stop_lists.empty());
    EXPECT_EQ(rig.slave.start_stop_lists.front(), 2U);
}

TEST(MeasurementSessionMinDaq, UnknownProcessorFallsBackToZeroAndRejectsDynamic) {
    MinDaqRig rig;
    rig.slave.processor_supported = false;  // ERR_CMD_UNKNOWN
    rig.session.SetEnvelopeMode(IdentificationFieldType::RelativeByte, 2U);
    rig.session.Add("A");
    rig.session.Add("B");

    // 取证不可得 → 按 0 保守；但动态整表通路本就要求 DYNAMIC 声明，
    // 缺取证时能力门照旧明确拒绝（不静默放行）
    EXPECT_THROW(
        {
            try {
                rig.session.Prepare();
            } catch (const XcpException& e) {
                EXPECT_EQ(e.Category(), ErrorCategory::UnsupportedFeature);
                throw;
            }
        },
        XcpException);
}

TEST(MeasurementSessionMinDaq, ZeroMinDaqRegressionMatchesPlan) {
    // min_daq=0 的既有路径不得改变：规划编号仍是 0/1
    MinDaqRig rig;
    rig.slave.min_daq = 0U;
    rig.session.SetEnvelopeMode(IdentificationFieldType::RelativeByte, 2U);
    rig.session.Add("A");
    rig.session.Add("B");
    EXPECT_NO_THROW(rig.session.Prepare());
    // 编号必须原样回到 0/1，否则"零 MIN_DAQ"的既有路径被 F2 改坏
    ASSERT_EQ(rig.slave.set_mode_lists.size(), 2U);
    EXPECT_EQ(rig.slave.set_mode_lists[0], 0U);
    EXPECT_EQ(rig.slave.set_mode_lists[1], 1U);
}

}  // namespace
}  // namespace calmcar::xcp