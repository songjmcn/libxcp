/**
 * @file measurement_runtime_profile_test.cpp
 * @brief 测量子系统运行时画像的核心侧测试：从站取证、校验顺序与 Profile 应用。
 *
 * 本目标只链接核心 libxcp，不依赖 A2L 桥接层/适配器/动态库：运行时画像的
 * 构建与应用（原 adapter/measurement_runtime_profile）已迁入核心测量子系统。
 */

#include "libxcp/measurement/measurement_runtime_profile.hpp"

#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_result.hpp"
#include "libxcp/measurement/measurement_session.hpp"
#include "libxcp/protocol_types.hpp"
#include "libxcp/xcp_master.hpp"
#include "mock_transport.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace calmcar::xcp {
namespace {

/// @brief 最小核心测量数据库：仅用于验证 Profile 可写入新建会话。
class EmptyMeasurementDatabase final : public IMeasurementDatabase {
public:
    /// @brief 任意符号均视为不存在。
    MeasurementResult<MeasurementSymbolInfo> Find(
        std::string_view name) const override {
        return MeasurementError{MeasurementErrorCode::NotFound, "not found",
                                std::string{name}};
    }
    /// @brief 无换算能力，按未实现报告。
    MeasurementResult<MeasurementValue> ToPhysical(
        std::string_view name, BytesView /*raw*/) const override {
        return MeasurementError{MeasurementErrorCode::UnsupportedConversion,
                                "not implemented", std::string{name}};
    }
};

class RuntimeProfileSlave {
public:
    std::uint8_t key_byte{0xC0};
    std::uint8_t connect_mode_basic{0xC0};
    std::uint8_t event_max_daq_lists{0xFF};
    std::uint16_t max_daq{4};
    std::uint16_t max_event_channel{0xFF};
    std::uint8_t min_daq{0};
    std::uint8_t daq_properties{0x11};
    std::uint8_t timestamp_mode{0x0C};
    std::uint16_t timestamp_ticks{3};
    std::uint8_t daq_granularity{1};
    std::uint8_t max_daq_entry_size{8};
    std::uint8_t event_cycle{5};
    std::uint8_t event_unit{2};
    std::uint8_t resource_protection{0};
    bool event_supported{true};
    std::vector<std::uint16_t> queried_events;

    Bytes operator()(BytesView packet) {
        if (packet.empty()) return {};
        const auto command = static_cast<CommandCode>(packet[0]);
        switch (command) {
            case CommandCode::Connect:
                return Res(
                    {0x15, connect_mode_basic, 0x08, 0x00, 0x08, 0x10, 0x10});
            case CommandCode::GetStatus:
                return Res({0x00, resource_protection, 0x01, 0x07, 0x00});
            case CommandCode::GetCommModeInfo:
                return Res({0x00, 0x0E, 0x00, 0x04, 0x02, 0x08, 0x13});
            case CommandCode::GetPagProcessorInfo:
            case CommandCode::Synch:
                return Err(calmcar::xcp::ErrorCode::CmdUnknown);
            case CommandCode::Disconnect:
                return Res({});
            case CommandCode::GetDaqProcessorInfo:
                return Res(
                    {daq_properties, static_cast<std::uint8_t>(max_daq & 0xFFU),
                     static_cast<std::uint8_t>(max_daq >> 8U),
                     static_cast<std::uint8_t>(max_event_channel & 0xFFU),
                     static_cast<std::uint8_t>(max_event_channel >> 8U),
                     min_daq, key_byte});
            case CommandCode::GetDaqResolutionInfo:
                return Res({daq_granularity, max_daq_entry_size, 0x01, 0x08,
                            timestamp_mode,
                            static_cast<std::uint8_t>(timestamp_ticks & 0xFFU),
                            static_cast<std::uint8_t>(timestamp_ticks >> 8U)});
            case CommandCode::GetDaqEventInfo:
                if (!event_supported)
                    return Err(calmcar::xcp::ErrorCode::CmdUnknown);
                if (packet.size() >= 4U) {
                    queried_events.push_back(
                        static_cast<std::uint16_t>(packet[2]) |
                        (static_cast<std::uint16_t>(packet[3]) << 8U));
                }
                return Res({0x01, event_max_daq_lists, 0x05, event_cycle,
                            event_unit, 0xFF});
            default:
                return Err(calmcar::xcp::ErrorCode::CmdUnknown);
        }
    }

private:
    static Bytes Res(std::initializer_list<std::uint8_t> body) {
        Bytes bytes{static_cast<std::uint8_t>(PacketType::Res)};
        bytes.insert(bytes.end(), body.begin(), body.end());
        return bytes;
    }
    static Bytes Err(calmcar::xcp::ErrorCode code) {
        return Bytes{static_cast<std::uint8_t>(PacketType::Err),
                     static_cast<std::uint8_t>(code)};
    }
};

std::unique_ptr<XcpMaster> MakeProfileMaster(RuntimeProfileSlave& slave) {
    auto transport = std::make_unique<test::MockTransport>();
    transport->SetResponse(
        [&slave](BytesView packet) { return slave(packet); });
    auto master =
        std::make_unique<XcpMaster>(std::move(transport), XcpMasterOptions{});
    master->Connect();
    return master;
}

// ---------------------------------------------------------------------------
// Find 字段映射
// ---------------------------------------------------------------------------

TEST(MeasurementRuntimeProfile,
     AcceptsOnlyAbsoluteTimestampFreeProfile) {
    RuntimeProfileSlave slave;
    slave.key_byte = 0x00U;
    slave.timestamp_mode = 0x00U;
    auto master = MakeProfileMaster(slave);
    const std::array<DaqEventExpectation, 1> events{{
        {"event0", "event0", 0U, 5U, 2U, 1U, 0xFFU},
    }};

    const auto profile = BuildMeasurementRuntimeProfile(*master, events);
    ASSERT_TRUE(profile.HasValue()) << profile.ErrorInfo().message;
    EXPECT_EQ(profile.Value().identification_field_type,
              IdentificationFieldType::Absolute);
    EXPECT_EQ(profile.Value().identification_header_bytes, 1U);
    EXPECT_EQ(profile.Value().daq_entry_granularity_bytes, 1U);
    EXPECT_EQ(profile.Value().max_daq_entry_size_elements, 8U);
    EXPECT_EQ(slave.queried_events, (std::vector<std::uint16_t>{0U}));
}

TEST(MeasurementRuntimeProfile, RejectsUnverifiedModesAndEvents) {
    const std::array<DaqEventExpectation, 1> event{{
        {"event0", "event0", 0U, 5U, 2U, 1U, 0xFFU},
    }};
    {
        RuntimeProfileSlave slave;
        slave.key_byte = 0x10U;  // 地址扩展模式为 ODT，本库仅支持 FREE(0)。
        slave.timestamp_mode = 0x00U;
        auto master = MakeProfileMaster(slave);
        EXPECT_FALSE(
            BuildMeasurementRuntimeProfile(*master, event).HasValue());
    }
    {
        RuntimeProfileSlave slave;
        slave.key_byte = 0x00U;
        slave.timestamp_mode = 0x0CU;  // 固定 32-bit 时间戳：C1 后受支持
        auto master = MakeProfileMaster(slave);
        auto profile = BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_TRUE(profile.HasValue()) << profile.ErrorInfo().message;
        // 固定时间戳按 XCPlite 厂商约定换算，并如实记录采用了该约定。
        EXPECT_TRUE(profile.Value().used_xcplite_timestamp_unit_convention);
        EXPECT_GT(profile.Value().timestamp_unit_ns, 0U);
    }
    {
        RuntimeProfileSlave slave;
        slave.key_byte = 0x00U;
        slave.timestamp_mode = 0x00U;
        auto master = MakeProfileMaster(slave);
        auto no_daq_event = event;
        no_daq_event[0].max_daq_list = 0U;
        EXPECT_FALSE(
            BuildMeasurementRuntimeProfile(*master, no_daq_event)
                .HasValue());
    }
}

TEST(MeasurementRuntimeProfile,
     CrossChecksLiveProfileAndAllBoundEvents) {
    RuntimeProfileSlave slave;
    auto master = MakeProfileMaster(slave);
    const std::array<DaqEventExpectation, 2> events{{
        {"event0", "event0", 0U, 5U, 2U, 1U, 0xFFU},
        {"event4", "event4", 4U, 5U, 2U, 1U, 0xFFU},
    }};

    const auto profile = BuildMeasurementRuntimeProfile(*master, events);
    ASSERT_TRUE(profile.HasValue()) << profile.ErrorInfo().message;
    EXPECT_EQ(profile.Value().identification_field_type,
              IdentificationFieldType::RelativeWordAligned);
    EXPECT_EQ(profile.Value().identification_header_bytes, 4U);
    EXPECT_EQ(profile.Value().timestamp_unit_ns, 3U);
    EXPECT_TRUE(profile.Value().timestamp_first_odt_only);
    EXPECT_TRUE(profile.Value().daq_entry_capabilities
                    .supports_contiguous_1d_arrays);
    EXPECT_EQ(profile.Value().daq_entry_capabilities.entry_granularity_bytes,
              1U);
    EXPECT_EQ(profile.Value().daq_entry_capabilities.max_entry_size_elements, 8U);
    EXPECT_EQ(slave.queried_events, (std::vector<std::uint16_t>{0U, 4U}));

    EmptyMeasurementDatabase db;
    MeasurementSession session(db);
    EXPECT_NO_THROW(ApplyMeasurementRuntimeProfile(session, profile.Value()));
}

TEST(MeasurementRuntimeProfile, RejectsUnknownEntryLimitsBeforeEvents) {
    const std::array<DaqEventExpectation, 1> event{{
        {"event", "event", 0U, 5U, 2U, 1U, 0xFFU},
    }};
    for (const auto [granularity, max_entry] :
         {std::pair<std::uint8_t, std::uint8_t>{0U, 8U},
          std::pair<std::uint8_t, std::uint8_t>{1U, 0U},
          std::pair<std::uint8_t, std::uint8_t>{2U, 8U}}) {
        RuntimeProfileSlave slave;
        slave.daq_granularity = granularity;
        slave.max_daq_entry_size = max_entry;
        auto master = MakeProfileMaster(slave);
        const auto profile = BuildMeasurementRuntimeProfile(*master, event);
        EXPECT_FALSE(profile.HasValue());
        EXPECT_TRUE(slave.queried_events.empty());
    }
}

TEST(DaqRuntimeProfiles, RejectsProtectedDaqBeforeConfiguration) {
    const std::array<DaqEventExpectation, 1> event{{
        {"event", "event", 0U, 5U, 2U, 1U, 0xFFU},
    }};
    {
        RuntimeProfileSlave slave;
        slave.resource_protection = static_cast<std::uint8_t>(Resource::Daq);
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_NE(result.ErrorInfo().message.find("不发送 FREE_DAQ"),
                  std::string::npos);
    }
    {
        RuntimeProfileSlave slave;
        slave.resource_protection = static_cast<std::uint8_t>(Resource::Daq);
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_NE(result.ErrorInfo().message.find("不发送 FREE_DAQ"),
                  std::string::npos);
    }
}

TEST(MeasurementRuntimeProfile, RejectsUnknownOrMismatchedFacts) {
    const std::array<DaqEventExpectation, 1> event{{
        {"event", "event", 0U, 5U, 2U, 1U, 0xFFU},
    }};
    {
        RuntimeProfileSlave slave;
        slave.key_byte =
            0x80U;  // wire code 2 = RelativeWord：C1 后按规范自动支持
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_TRUE(result.HasValue()) << result.ErrorInfo().message;
        EXPECT_EQ(result.Value().identification_field_type,
                  IdentificationFieldType::RelativeWord);
        // 头长按规范 Figure 52 由模式唯一决定为 3 字节。
        EXPECT_EQ(result.Value().identification_header_bytes, 3U);
    }
    {
        RuntimeProfileSlave slave;
        slave.daq_properties = 0x10U;  // 仅 kTimestamp，未声明 DYNAMIC
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().code,
                  MeasurementErrorCode::DaqConfigurationError);
    }
    {
        RuntimeProfileSlave slave;
        slave.daq_properties = 0x01U;  // 仅 DYNAMIC：C1 后不再要求 kTimestamp
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_TRUE(result.HasValue()) << result.ErrorInfo().message;
    }
    {
        RuntimeProfileSlave slave;
        slave.timestamp_mode = 0x7CU;  // Unknown XCPlite unit code 7.
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().code,
                  MeasurementErrorCode::DaqConfigurationError);
    }
    {
        RuntimeProfileSlave slave;
        slave.event_cycle = 6U;
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().symbol, "event");
    }
    {
        RuntimeProfileSlave slave;
        slave.event_supported = false;
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().symbol, "event");
    }
    {
        RuntimeProfileSlave slave;
        slave.connect_mode_basic = 0xC1U;  // Motorola byte order.
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_NE(result.ErrorInfo().message.find("Intel 字节序"),
                  std::string::npos);
    }
    {
        RuntimeProfileSlave slave;
        slave.event_max_daq_lists = 0U;
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().symbol, "event");
    }
    {
        RuntimeProfileSlave slave;
        slave.max_event_channel = 2U;
        auto master = MakeProfileMaster(slave);
        const std::array<DaqEventExpectation, 1> out_of_range{{
            {"event", "event", 4U, 5U, 2U, 1U, 0xFFU},
        }};
        const auto result =
            BuildMeasurementRuntimeProfile(*master, out_of_range);
        ASSERT_FALSE(result.HasValue());
        EXPECT_EQ(result.ErrorInfo().symbol, "event");
    }
    {
        // XCPlite MAX_DAQ 是当前已分配列表数；未配置时为 0，仍应允许
        // 通过 profile 检查并在用户确认后执行动态分配。
        RuntimeProfileSlave slave;
        slave.max_daq = 0U;
        auto master = MakeProfileMaster(slave);
        const std::array<DaqEventExpectation, 2> events{{
            {"first", "first", 0U, 5U, 2U, 1U, 0xFFU},
            {"second", "second", 1U, 5U, 2U, 1U, 0xFFU},
        }};
        const auto result =
            BuildMeasurementRuntimeProfile(*master, events);
        ASSERT_TRUE(result.HasValue()) << result.ErrorInfo().message;
        EXPECT_EQ(slave.queried_events, (std::vector<std::uint16_t>{0U, 1U}));
    }
    {
        RuntimeProfileSlave slave;
        slave.min_daq = 1U;
        auto master = MakeProfileMaster(slave);
        const auto result =
            BuildMeasurementRuntimeProfile(*master, event);
        ASSERT_FALSE(result.HasValue());
        EXPECT_NE(result.ErrorInfo().message.find("从 0 开始"),
                  std::string::npos);
    }
}

TEST(MeasurementRuntimeProfile,
     RejectsEmptyEventEvidenceAndInvalidTimestamp) {
    RuntimeProfileSlave slave;
    auto master = MakeProfileMaster(slave);
    const std::span<const DaqEventExpectation> no_events;
    const auto empty =
        BuildMeasurementRuntimeProfile(*master, no_events);
    ASSERT_FALSE(empty.HasValue());
    EXPECT_EQ(empty.ErrorInfo().code,
              MeasurementErrorCode::DaqConfigurationError);

    const std::array<DaqEventExpectation, 1> event{{
        {"event", "event", 0U, 5U, 2U, 1U, 0xFFU},
    }};
    {
        RuntimeProfileSlave zero_ticks;
        zero_ticks.timestamp_ticks = 0U;
        auto zero_tick_master = MakeProfileMaster(zero_ticks);
        const auto zero_tick =
            BuildMeasurementRuntimeProfile(*zero_tick_master, event);
        ASSERT_FALSE(zero_tick.HasValue());
    }

    slave.timestamp_mode = 0x04U;  // 32-bit 字段但非固定模式。
    const auto not_fixed =
        BuildMeasurementRuntimeProfile(*master, event);
    // C1 后非固定时间戳不再拒绝：时间戳单位未知（0），
    // 由上层显式注入，绝不猜测（帧时间戳标记为 invalid）。
    ASSERT_TRUE(not_fixed.HasValue()) << not_fixed.ErrorInfo().message;
    EXPECT_EQ(not_fixed.Value().timestamp_unit_ns, 0U);
    EXPECT_FALSE(
        not_fixed.Value().used_xcplite_timestamp_unit_convention);
}


}  // namespace
}  // namespace calmcar::xcp
