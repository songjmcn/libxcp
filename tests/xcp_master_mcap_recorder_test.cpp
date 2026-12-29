/**
 * @file xcp_master_mcap_recorder_test.cpp
 * @brief MCAP 录制器与 DAQ 帧编解码单元测试（设计 §8 录制侧）。
 *
 * 覆盖 code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md §8：
 * - 编解码往返：全物理类型/数组/字符串/bool/invalid+error、counter
 *   有无、timestamp 标志与三种来源；截断/非法 tag/未知标志位/计数
 *   不符/尾部多余字节一律 fail-closed；
 * - 录制回读：channel topic/metadata、Schema JSON 元数据（地址/扩展/
 *   类型/换算）、逐消息 raw 与物理值、sequence 递增；
 * - 多 event/多 ODT 独立 channel；小容量队列丢帧 written+dropped==N；
 * - 生命周期：Open 前 Push 忽略、Stop 幂等、未 Open Stop 安全、
 *   Stop 后 Push 忽略、运行中拒绝重复 Open、重 Open 统计清零；
 * - 失败路径：已存在文件拒绝、无效目录、变量元数据缺失 fail-closed；
 * - 附件与 Metadata：字节一致、字段齐全、空附件不写 Attachment。
 *
 * 本 TU 自行定义 MCAP_IMPLEMENTATION 引入 mcap reader（设计 §8）；
 * 同目标的 mcap_recorder.cpp 须以 XCP_MCAP_RECORDER_NO_MCAP_IMPL
 * 编译，避免同一可执行文件出现两个 mcap 实现 TU。
 */

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "libxcp/measurement/measurement_sample.hpp"
#include "tools/xcp_master/mcap_recorder.hpp"
#include "tools/xcp_master/xcp_daq_frame_codec.hpp"

namespace {

namespace xcp = calmcar::xcp;
namespace tools = calmcar::xcp::tools;

/// @brief 构造标量样本（raw 字节 + 物理值；时间戳由帧统一盖章）。
xcp::MeasurementSample MakeScalar(std::string name,
                                  xcp::MeasurementValue value,
                                  xcp::Bytes raw) {
    xcp::MeasurementSample sample;
    sample.name = std::move(name);
    sample.value = std::move(value);
    sample.raw = std::move(raw);
    return sample;
}

/// @brief 按生产端约定把帧时间戳盖到每个样本（往返比对前提）。
void StampSamples(xcp::MeasurementFrame& frame) {
    for (xcp::MeasurementSample& sample : frame.samples) {
        sample.timestamp = frame.timestamp;
    }
}

/// @brief 提取帧内样本名顺序（解码键序入参）。
std::vector<std::string> SampleNames(const xcp::MeasurementFrame& frame) {
    std::vector<std::string> names;
    names.reserve(frame.samples.size());
    for (const xcp::MeasurementSample& sample : frame.samples) {
        names.push_back(sample.name);
    }
    return names;
}

/// @brief 单标量 int64 帧（生命周期/队列/失败路径用例的最小帧）。
xcp::MeasurementFrame MakeSingleScalarFrame(std::uint16_t daq_list,
                                            std::uint8_t odt,
                                            std::int64_t value,
                                            std::size_t raw_size = 4) {
    xcp::MeasurementFrame frame;
    frame.daq_list = daq_list;
    frame.odt = odt;
    frame.timestamp = std::chrono::nanoseconds{1000};
    frame.timestamp_raw = 1;
    frame.timestamp_valid = true;
    frame.timestamp_source = xcp::MeasurementTimestampSource::Dto;
    frame.samples.push_back(
        MakeScalar("ECU::x", value, xcp::Bytes(raw_size, std::uint8_t{0xA5})));
    StampSamples(frame);
    return frame;
}

/// @brief 逐字段比对测量帧（编解码往返/录制回读共用）。
void ExpectFramesEqual(const xcp::MeasurementFrame& actual,
                       const xcp::MeasurementFrame& expected) {
    EXPECT_EQ(actual.daq_list, expected.daq_list);
    EXPECT_EQ(actual.odt, expected.odt);
    EXPECT_EQ(actual.timestamp, expected.timestamp);
    EXPECT_EQ(actual.timestamp_raw, expected.timestamp_raw);
    EXPECT_EQ(actual.timestamp_valid, expected.timestamp_valid);
    EXPECT_EQ(actual.counter, expected.counter);
    EXPECT_EQ(actual.counter_lost_before, expected.counter_lost_before);
    EXPECT_EQ(actual.sample_index, expected.sample_index);
    EXPECT_EQ(actual.sample_count, expected.sample_count);
    EXPECT_EQ(actual.timestamp_source, expected.timestamp_source);
    ASSERT_EQ(actual.samples.size(), expected.samples.size());
    for (std::size_t i = 0; i < actual.samples.size(); ++i) {
        const xcp::MeasurementSample& a = actual.samples[i];
        const xcp::MeasurementSample& e = expected.samples[i];
        EXPECT_EQ(a.name, e.name) << "样本 " << i;
        EXPECT_EQ(a.timestamp, e.timestamp) << "样本 " << i;
        EXPECT_EQ(a.value, e.value) << "样本 " << i;
        EXPECT_EQ(a.raw, e.raw) << "样本 " << i;
        EXPECT_EQ(a.valid, e.valid) << "样本 " << i;
        EXPECT_EQ(a.error, e.error) << "样本 " << i;
        EXPECT_EQ(a.is_array, e.is_array) << "样本 " << i;
        EXPECT_EQ(a.elements, e.elements) << "样本 " << i;
    }
}

/// @brief 编码→解码→逐字段一致（成功时 error 不被修改）。
void ExpectCodecRoundTrip(const xcp::MeasurementFrame& frame) {
    const std::vector<std::byte> bytes = tools::EncodeXcpDaqFrame(frame);
    const std::vector<std::string> names = SampleNames(frame);
    xcp::MeasurementFrame decoded;
    std::string error = "哨兵";
    ASSERT_TRUE(tools::DecodeXcpDaqFrame(bytes.data(), bytes.size(), names,
                                         decoded, error))
        << error;
    EXPECT_EQ(error, "哨兵");
    ExpectFramesEqual(decoded, frame);
}

/// @brief 字符串 → mcap 字节数组（附件字节比对用）。
std::vector<std::byte> BytesOf(const std::string& text) {
    return std::vector<std::byte>(
        reinterpret_cast<const std::byte*>(text.data()),
        reinterpret_cast<const std::byte*>(text.data() + text.size()));
}

/// @brief Schema 数据字节 → 字符串（JSON 解析用）。
std::string SchemaText(const mcap::SchemaPtr& schema) {
    return std::string(reinterpret_cast<const char*>(schema->data.data()),
                       schema->data.size());
}

/// @brief 打开录制文件并读 summary（NoFallbackScan 顺带验证 footer）。
void OpenForRead(mcap::McapReader& reader, const std::string& path) {
    const mcap::Status open_status = reader.open(path);
    ASSERT_TRUE(open_status.ok()) << open_status.message;
    const mcap::Status summary_status =
        reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
    ASSERT_TRUE(summary_status.ok()) << summary_status.message;
}

/// @brief 富元数据变量（Schema 字段断言用；地址/换算/限位齐全）。
tools::RecordedVariableMeta MakeRichMeta(const std::string& name,
                                         std::uint16_t event_channel) {
    tools::RecordedVariableMeta meta;
    meta.name = name;
    meta.module_name = "ECU";
    meta.description = "发动机转速";
    meta.address = 0x40001000ULL;
    meta.address_extension = 1;
    meta.data_type = "FLOAT64_IEEE";
    meta.element_size_bytes = 8;
    meta.byte_order = "MsbLast";
    meta.array_order = "RowMajor";
    meta.bit_mask = 0xFFULL;
    meta.daq_bit_offset = 3;
    meta.conversion_json =
        R"({"kind":"linear","unit":"rpm",)"
        R"("coefficients":{"offset":0.0,"factor":0.1}})";
    meta.ref_memory_segment = "RAM";
    meta.memory_segment_json = R"({"name":"RAM","start":1073741824})";
    meta.have_limit = true;
    meta.lower_limit = -1000.0;
    meta.upper_limit = 8000.0;
    meta.event_channel = event_channel;
    return meta;
}

/// @brief 测试夹具：每用例独占临时目录，结束整体删除。
class XcpMasterMcapRecorderTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info =
            ::testing::UnitTest::GetInstance()->current_test_info();
        const auto nonce =
            std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        dir_ = std::filesystem::temp_directory_path() /
               ("libxcp-mcap-recorder-" + std::string(info->name()) + "-" +
                std::to_string(nonce));
        std::filesystem::create_directories(dir_, ec);
        ASSERT_FALSE(ec) << ec.message();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// @brief 临时目录内文件路径。
    std::string Path(const std::string& name) const {
        return (dir_ / name).string();
    }

    std::filesystem::path dir_;  ///< 本用例独占临时目录
};

// ----------------------------------------------------------------------------
// §8.1 编解码往返
// ----------------------------------------------------------------------------

/// @brief 全标量类型往返：i64/u64/f64/bool/string + counter + Dto 时间戳。
TEST_F(XcpMasterMcapRecorderTest, CodecRoundTripAllScalarTypes) {
    xcp::MeasurementFrame frame;
    frame.daq_list = 3;
    frame.odt = 2;
    frame.timestamp = std::chrono::nanoseconds{1234567890123LL};
    frame.timestamp_raw = 0xDEADBEEFCAFEULL;
    frame.timestamp_valid = true;
    frame.counter = 17;
    frame.counter_lost_before = 2;
    frame.sample_index = 1;
    frame.sample_count = 4;
    frame.timestamp_source = xcp::MeasurementTimestampSource::Dto;
    frame.samples.push_back(MakeScalar("ECU::i64", std::int64_t{-9876543210LL},
                                       {0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
                                        0x77, 0x88}));
    frame.samples.push_back(
        MakeScalar("ECU::u64", std::uint64_t{0xFFFFFFFFFFFFFFFFULL},
                   {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}));
    frame.samples.push_back(MakeScalar("ECU::f64", 3.141592653589793,
                                       {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                        0xF0, 0x3F}));
    frame.samples.push_back(MakeScalar("ECU::flag", true, {0x01}));
    frame.samples.push_back(MakeScalar("ECU::text",
                                       std::string("你好, XCP 录制"),
                                       {0xE4, 0xBD, 0xA0, 0xE5, 0xA5, 0xBD}));
    StampSamples(frame);
    ExpectCodecRoundTrip(frame);
}

/// @brief 数组 + invalid+error 往返：无 counter、timestamp_valid=false。
TEST_F(XcpMasterMcapRecorderTest, CodecRoundTripArrayInvalidNoTimestamp) {
    xcp::MeasurementFrame frame;
    frame.daq_list = 0;
    frame.odt = 0;
    frame.timestamp = std::chrono::nanoseconds{555};
    frame.timestamp_raw = 42;
    frame.timestamp_valid = false;
    frame.timestamp_source = xcp::MeasurementTimestampSource::None;
    xcp::MeasurementSample array;
    array.name = "ECU::arr";
    array.is_array = true;
    array.raw = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    array.elements = {std::int64_t{-1}, std::uint64_t{2}, 0.25, false,
                      std::string("元素")};
    frame.samples.push_back(array);
    xcp::MeasurementSample invalid;
    invalid.name = "ECU::bad";
    invalid.valid = false;
    invalid.error = "换算失败: 超出物理范围";
    invalid.raw = {0xAA, 0xBB};
    frame.samples.push_back(invalid);
    StampSamples(frame);
    ExpectCodecRoundTrip(frame);
}

/// @brief Reconstructed 时间戳 + counter=255 边界往返。
TEST_F(XcpMasterMcapRecorderTest, CodecRoundTripReconstructedCounter) {
    xcp::MeasurementFrame frame = MakeSingleScalarFrame(5, 3, -7);
    frame.timestamp = std::chrono::nanoseconds{999};
    frame.timestamp_raw = 0;
    frame.timestamp_valid = true;
    frame.counter = 255;
    frame.counter_lost_before = 0;
    frame.timestamp_source = xcp::MeasurementTimestampSource::Reconstructed;
    StampSamples(frame);
    ExpectCodecRoundTrip(frame);
}

/// @brief 任意前缀截断均拒绝（fail-closed，绝不越界读）。
TEST_F(XcpMasterMcapRecorderTest, CodecDecodeRejectsEveryTruncation) {
    const xcp::MeasurementFrame frame = MakeSingleScalarFrame(1, 0, -42);
    const std::vector<std::byte> bytes = tools::EncodeXcpDaqFrame(frame);
    const std::vector<std::string> names = SampleNames(frame);
    ASSERT_FALSE(bytes.empty());
    for (std::size_t cut = 0; cut < bytes.size(); ++cut) {
        xcp::MeasurementFrame out;
        std::string error;
        EXPECT_FALSE(tools::DecodeXcpDaqFrame(bytes.data(), cut, names, out,
                                              error))
            << "截断长度 " << cut;
        EXPECT_FALSE(error.empty()) << "截断长度 " << cut;
    }
    // 空指针 + 非零长度同样拒绝
    xcp::MeasurementFrame out;
    std::string error;
    EXPECT_FALSE(
        tools::DecodeXcpDaqFrame(nullptr, 8, names, out, error));
    EXPECT_NE(error.find("数据指针为空"), std::string::npos) << error;
}

/// @brief 非法物理值 tag（合法 0..4，篡改为 5）拒绝。
TEST_F(XcpMasterMcapRecorderTest, CodecDecodeRejectsIllegalPhysicalTag) {
    const xcp::MeasurementFrame frame = MakeSingleScalarFrame(1, 0, -42);
    std::vector<std::byte> bytes = tools::EncodeXcpDaqFrame(frame);
    // 无 counter 帧头 28 字节 + sample_flags(1) + raw_size(2) + raw
    const std::size_t tag_offset =
        28 + 1 + 2 + frame.samples[0].raw.size();
    ASSERT_LT(tag_offset, bytes.size());
    bytes[tag_offset] = std::byte{5};
    xcp::MeasurementFrame out;
    std::string error;
    EXPECT_FALSE(tools::DecodeXcpDaqFrame(bytes.data(), bytes.size(),
                                          SampleNames(frame), out, error));
    EXPECT_NE(error.find("非法物理值 tag"), std::string::npos) << error;
}

/// @brief 未知标志位/非法时间戳来源/变量计数不符/尾部多余字节均拒绝。
TEST_F(XcpMasterMcapRecorderTest, CodecDecodeRejectsBadFlagsSourceCountTail) {
    const xcp::MeasurementFrame frame = MakeSingleScalarFrame(2, 1, 7);
    const std::vector<std::byte> base = tools::EncodeXcpDaqFrame(frame);
    const std::vector<std::string> names = SampleNames(frame);
    const auto expect_reject = [&](const std::vector<std::byte>& bytes,
                                   const std::vector<std::string>& use_names,
                                   const char* fragment) {
        xcp::MeasurementFrame out;
        std::string error;
        EXPECT_FALSE(tools::DecodeXcpDaqFrame(bytes.data(), bytes.size(),
                                              use_names, out, error));
        EXPECT_NE(error.find(fragment), std::string::npos) << error;
    };
    // frame_flags@3：未知 bit2
    std::vector<std::byte> bad = base;
    bad[3] = std::byte{0x04};
    expect_reject(bad, names, "未知 frame_flags");
    // timestamp_source@20：合法 0..2，篡改为 3
    bad = base;
    bad[20] = std::byte{3};
    expect_reject(bad, names, "非法 timestamp_source");
    // sample_flags@28（无 counter 帧头 28 字节）：未知 bit3
    bad = base;
    bad[28] = std::byte{0x08};
    expect_reject(bad, names, "未知 sample_flags");
    // Schema 变量数与帧内 variable_count 不符
    expect_reject(base, {}, "变量计数不符");
    // 尾部追加 1 字节
    bad = base;
    bad.push_back(std::byte{0x00});
    expect_reject(bad, names, "尾部多余字节");
}

// ----------------------------------------------------------------------------
// §8.2 录制回读（channel/schema/逐消息 raw 与物理值/sequence）
// ----------------------------------------------------------------------------

/// @brief 录制→reader 回读全量校验（设计 §8.2 + §8.7 附件/元数据）。
TEST_F(XcpMasterMcapRecorderTest, RecordReadBackFullFidelity) {
    const std::string kA2lText =
        "ASAP2_VERSION 1 71\n"
        "/begin PROJECT demo \"录制测试\"\n"
        "/end PROJECT\n";
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::speed", MakeRichMeta("ECU::speed", 7));
    tools::RecordedVariableMeta label = MakeRichMeta("ECU::label", 7);
    label.description = "";
    label.data_type = "STRING";
    label.element_size_bytes = 16;
    label.daq_bit_offset = 5;
    label.conversion_json = "";
    label.memory_segment_json = "";
    desc.variables.emplace("ECU::label", label);
    // 事件元数据（设计 §4.1）：channel metadata 应含完整事件归组字段。
    tools::RecordedEventMeta event_meta;
    event_meta.name = "EngineCycle";
    event_meta.short_name = "Eng";
    event_meta.type = 1;
    event_meta.max_daq_list = 4;
    event_meta.time_cycle = 10;
    event_meta.time_unit = 3;
    desc.events.emplace(7, event_meta);
    desc.endpoint = "tcp://127.0.0.1:5555";
    desc.a2l_path = Path("demo.a2l");
    desc.session_json =
        R"({"max_dto":8,"address_granularity":1,"byte_order":"MsbLast"})";
    desc.a2l_attachment = kA2lText;

    // 同一 (daq_list,odt) 连推 3 帧，物理值逐帧变化
    std::vector<xcp::MeasurementFrame> frames;
    for (int i = 0; i < 3; ++i) {
        xcp::MeasurementFrame frame;
        frame.daq_list = 1;
        frame.odt = 0;
        frame.timestamp = std::chrono::nanoseconds{1000000 + i * 1000};
        frame.timestamp_raw = static_cast<std::uint64_t>(100 + i);
        frame.timestamp_valid = true;
        frame.counter = static_cast<std::uint8_t>(i);
        frame.timestamp_source = xcp::MeasurementTimestampSource::Dto;
        frame.samples.push_back(MakeScalar(
            "ECU::speed", 1000.5 + i, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                      0xF0, 0x3F}));
        frame.samples.push_back(MakeScalar(
            "ECU::label", std::string("档位-") + std::to_string(i),
            {0x01, 0x02}));
        StampSamples(frame);
        frames.push_back(frame);
    }

    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("rec.mcap"), desc, error)) << error;
    EXPECT_TRUE(recorder.Running());
    for (const xcp::MeasurementFrame& frame : frames) {
        recorder.Push(frame);
    }
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_EQ(stats.frames_written, 3U);
    EXPECT_EQ(stats.frames_dropped, 0U);
    EXPECT_EQ(stats.channels_created, 1U);
    EXPECT_TRUE(stats.last_error.empty()) << stats.last_error;
    EXPECT_FALSE(recorder.Running());

    mcap::McapReader reader;
    OpenForRead(reader, Path("rec.mcap"));
    ASSERT_TRUE(reader.header().has_value());
    EXPECT_EQ(reader.header()->profile, "xcp");
    ASSERT_TRUE(reader.statistics().has_value());
    EXPECT_EQ(reader.statistics()->messageCount, 3U);
    EXPECT_EQ(reader.statistics()->channelCount, 1U);
    EXPECT_EQ(reader.statistics()->schemaCount, 1U);
    EXPECT_EQ(reader.statistics()->metadataCount, 1U);
    EXPECT_EQ(reader.statistics()->attachmentCount, 1U);

    // ---- channel：topic/编码/metadata ----
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 1U);
    const mcap::ChannelPtr channel = channels.begin()->second;
    const std::string kTopic = "event/7/daq/1/odt/0";
    EXPECT_EQ(channel->topic, kTopic);
    EXPECT_EQ(channel->messageEncoding, "xcp-daq-frame");
    EXPECT_EQ(channel->metadata.at("event_channel"), "7");
    EXPECT_EQ(channel->metadata.at("daq_list"), "1");
    EXPECT_EQ(channel->metadata.at("odt"), "0");
    EXPECT_EQ(channel->metadata.at("event_name"), "EngineCycle");
    EXPECT_EQ(channel->metadata.at("event_short_name"), "Eng");
    EXPECT_EQ(channel->metadata.at("event_type"), "1");
    EXPECT_EQ(channel->metadata.at("time_cycle"), "10");
    EXPECT_EQ(channel->metadata.at("time_unit"), "3");
    EXPECT_EQ(channel->metadata.at("max_daq_list"), "4");

    // ---- Schema JSON：变量顺序 = 首帧样本顺序，元数据逐字段 ----
    const mcap::SchemaPtr schema = reader.schema(channel->schemaId);
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(schema->name, kTopic);
    EXPECT_EQ(schema->encoding, "json");
    const nlohmann::json doc = nlohmann::json::parse(SchemaText(schema));
    EXPECT_EQ(doc["encoding"], "xcp-daq-frame/1");
    EXPECT_FALSE(doc["layout"].get<std::string>().empty());
    ASSERT_TRUE(doc["variables"].is_array());
    ASSERT_EQ(doc["variables"].size(), 2U);
    const nlohmann::json& speed = doc["variables"][0];
    EXPECT_EQ(speed["name"], "ECU::speed");
    EXPECT_EQ(speed["module"], "ECU");
    EXPECT_EQ(speed["description"], "发动机转速");
    EXPECT_EQ(speed["address"].get<std::uint64_t>(), 0x40001000ULL);
    EXPECT_EQ(speed["address_extension"].get<unsigned>(), 1U);
    EXPECT_EQ(speed["data_type"], "FLOAT64_IEEE");
    EXPECT_EQ(speed["element_size_bytes"].get<unsigned>(), 8U);
    EXPECT_TRUE(speed["dimensions"].empty());
    EXPECT_EQ(speed["byte_order"], "MsbLast");
    EXPECT_EQ(speed["array_order"], "RowMajor");
    EXPECT_EQ(speed["bit_mask"].get<std::uint64_t>(), 0xFFULL);
    EXPECT_EQ(speed["daq_bit_offset"].get<unsigned>(), 3U);
    ASSERT_TRUE(speed["conversion"].is_object());
    EXPECT_EQ(speed["conversion"]["kind"], "linear");
    EXPECT_EQ(speed["conversion"]["unit"], "rpm");
    EXPECT_EQ(speed["ref_memory_segment"], "RAM");
    ASSERT_TRUE(speed["memory_segment"].is_object());
    EXPECT_EQ(speed["memory_segment"]["name"], "RAM");
    EXPECT_TRUE(speed["have_limit"].get<bool>());
    EXPECT_DOUBLE_EQ(speed["lower_limit"].get<double>(), -1000.0);
    EXPECT_DOUBLE_EQ(speed["upper_limit"].get<double>(), 8000.0);
    EXPECT_EQ(speed["event_channel"].get<unsigned>(), 7U);
    const nlohmann::json& label_doc = doc["variables"][1];
    EXPECT_EQ(label_doc["name"], "ECU::label");
    EXPECT_EQ(label_doc["daq_bit_offset"].get<unsigned>(), 5U);
    EXPECT_TRUE(label_doc["conversion"].is_null());
    EXPECT_TRUE(label_doc["memory_segment"].is_null());
    // 解码键序取自 Schema（证明变量顺序即首帧样本顺序）
    std::vector<std::string> names;
    for (const auto& variable : doc["variables"]) {
        names.push_back(variable["name"].get<std::string>());
    }
    ASSERT_EQ(names, SampleNames(frames[0]));

    // ---- 逐消息：sequence 递增、时间戳、raw 与物理值往返 ----
    std::size_t index = 0;
    mcap::Timestamp prev_log_time = 0;
    auto view = reader.readMessages();
    for (const mcap::MessageView& message_view : view) {
        const mcap::Message& message = message_view.message;
        ASSERT_LT(index, frames.size());
        EXPECT_EQ(message.sequence, index);
        EXPECT_GT(message.logTime, 0U);
        EXPECT_EQ(message.publishTime, message.logTime);
        EXPECT_GE(message.logTime, prev_log_time);
        prev_log_time = message.logTime;
        xcp::MeasurementFrame decoded;
        std::string decode_error;
        ASSERT_TRUE(tools::DecodeXcpDaqFrame(
            message.data, static_cast<std::size_t>(message.dataSize), names,
            decoded, decode_error))
            << decode_error;
        ExpectFramesEqual(decoded, frames[index]);
        ++index;
    }
    EXPECT_TRUE(view.status().ok()) << view.status().message;
    EXPECT_EQ(index, 3U);

    // ---- Metadata(xcp_master.recording)：JSON 字段齐全 ----
    const auto& metadata_indexes = reader.metadataIndexes();
    ASSERT_EQ(metadata_indexes.count("xcp_master.recording"), 1U);
    mcap::Record record{};
    ASSERT_TRUE(mcap::McapReader::ReadRecord(
                    *reader.dataSource(),
                    metadata_indexes.find("xcp_master.recording")->second
                        .offset,
                    &record)
                    .ok());
    ASSERT_EQ(record.opcode, mcap::OpCode::Metadata);
    mcap::Metadata metadata;
    ASSERT_TRUE(mcap::McapReader::ParseMetadata(record, &metadata).ok());
    const nlohmann::json recording =
        nlohmann::json::parse(metadata.metadata.at("json"));
    EXPECT_EQ(recording["tool"], "xcp_master");
    EXPECT_EQ(recording["mode"], "daq");
    EXPECT_EQ(recording["endpoint"], desc.endpoint);
    EXPECT_EQ(recording["a2l_path"], desc.a2l_path);
    EXPECT_EQ(recording["session"]["max_dto"], 8);
    EXPECT_FALSE(recording["created_utc"].get<std::string>().empty());
    EXPECT_TRUE(recording["a2l_attached"].get<bool>());
    const std::vector<std::string> kWatched = {"ECU::label", "ECU::speed"};
    EXPECT_EQ(recording["watched"], kWatched);

    // ---- Attachment：A2L 字节一致 ----
    const auto& attachment_indexes = reader.attachmentIndexes();
    ASSERT_EQ(attachment_indexes.count("demo.a2l"), 1U);
    ASSERT_TRUE(mcap::McapReader::ReadRecord(
                    *reader.dataSource(),
                    attachment_indexes.find("demo.a2l")->second.offset,
                    &record)
                    .ok());
    ASSERT_EQ(record.opcode, mcap::OpCode::Attachment);
    mcap::Attachment attachment;
    ASSERT_TRUE(mcap::McapReader::ParseAttachment(record, &attachment).ok());
    EXPECT_EQ(attachment.name, "demo.a2l");
    EXPECT_EQ(attachment.mediaType, "text/plain");
    EXPECT_EQ(attachment.dataSize, kA2lText.size());
    EXPECT_NE(attachment.crc, 0U);
    const std::vector<std::byte> attachment_bytes(
        attachment.data, attachment.data + attachment.dataSize);
    EXPECT_EQ(attachment_bytes, BytesOf(kA2lText));
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.3 多 event / 多 ODT → 各自独立 channel 与 schema
// ----------------------------------------------------------------------------

/// @brief 不同 event/daq_list/odt 各自建 channel，sequence 独立 0 基。
TEST_F(XcpMasterMcapRecorderTest, RecordMultipleEventsAndOdts) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::speed", MakeRichMeta("ECU::speed", 1));
    tools::RecordedVariableMeta temp = MakeRichMeta("ECU::temp", 2);
    temp.data_type = "SLONG";
    desc.variables.emplace("ECU::temp", temp);
    desc.endpoint = "udp://0.0.0.0:5555";
    desc.a2l_path = Path("multi.a2l");
    desc.a2l_attachment = "ASAP2_VERSION 1 71\n";

    // speed 两个 ODT（list0/odt0 两帧、list0/odt1 一帧），temp 另一 event
    std::vector<xcp::MeasurementFrame> frames;
    frames.push_back(MakeSingleScalarFrame(0, 0, 10));
    frames.back().samples[0].name = "ECU::speed";
    frames.push_back(MakeSingleScalarFrame(0, 0, 20));
    frames.back().samples[0].name = "ECU::speed";
    frames.push_back(MakeSingleScalarFrame(0, 1, 30));
    frames.back().samples[0].name = "ECU::speed";
    frames.push_back(MakeSingleScalarFrame(1, 0, -40));
    frames.back().samples[0].name = "ECU::temp";

    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("multi.mcap"), desc, error)) << error;
    for (const xcp::MeasurementFrame& frame : frames) {
        recorder.Push(frame);
    }
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_EQ(stats.frames_written, 4U);
    EXPECT_EQ(stats.channels_created, 3U);
    EXPECT_TRUE(stats.last_error.empty()) << stats.last_error;

    mcap::McapReader reader;
    OpenForRead(reader, Path("multi.mcap"));
    EXPECT_EQ(reader.statistics()->schemaCount, 3U);
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 3U);
    // topic → (daq_list, odt, event_channel, 首变量名)
    const std::vector<std::tuple<std::string, std::string, std::string,
                                 std::string, std::string>>
        kExpected = {
            {"event/1/daq/0/odt/0", "1", "0", "0", "ECU::speed"},
            {"event/1/daq/0/odt/1", "1", "0", "1", "ECU::speed"},
            {"event/2/daq/1/odt/0", "2", "1", "0", "ECU::temp"}};
    for (const auto& [topic, event, list, odt, first_name] : kExpected) {
        bool found = false;
        for (const auto& [id, channel] : channels) {
            if (channel->topic != topic) {
                continue;
            }
            found = true;
            EXPECT_EQ(channel->metadata.at("event_channel"), event);
            EXPECT_EQ(channel->metadata.at("daq_list"), list);
            EXPECT_EQ(channel->metadata.at("odt"), odt);
            const mcap::SchemaPtr schema = reader.schema(channel->schemaId);
            ASSERT_NE(schema, nullptr);
            EXPECT_EQ(schema->name, topic);
            const nlohmann::json doc =
                nlohmann::json::parse(SchemaText(schema));
            ASSERT_EQ(doc["variables"].size(), 1U);
            EXPECT_EQ(doc["variables"][0]["name"], first_name);
        }
        EXPECT_TRUE(found) << "缺少 channel: " << topic;
    }
    // 每 channel sequence 独立 0 基递增
    std::map<std::string, std::vector<std::uint32_t>> sequences;
    auto view = reader.readMessages();
    for (const mcap::MessageView& message_view : view) {
        sequences[message_view.channel->topic].push_back(
            message_view.message.sequence);
    }
    EXPECT_TRUE(view.status().ok()) << view.status().message;
    EXPECT_EQ(sequences["event/1/daq/0/odt/0"],
              (std::vector<std::uint32_t>{0, 1}));
    EXPECT_EQ(sequences["event/1/daq/0/odt/1"],
              (std::vector<std::uint32_t>{0}));
    EXPECT_EQ(sequences["event/2/daq/1/odt/0"],
              (std::vector<std::uint32_t>{0}));
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.4 小容量队列丢帧（written + dropped == N 且 dropped > 0）
// ----------------------------------------------------------------------------

/// @brief 容量 4 快速 Push 20000 帧：丢最旧、计数守恒、sequence 连续。
TEST_F(XcpMasterMcapRecorderTest, SmallQueueDropsOldestFrames) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.endpoint = "tcp://127.0.0.1:5555";
    desc.a2l_path = Path("drop.a2l");
    tools::McapRecorder recorder(4);
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("drop.mcap"), desc, error)) << error;
    constexpr std::uint64_t kTotal = 20000;
    // 大 raw 帧加重写盘负担，紧循环入队确保触发队满丢帧
    const xcp::MeasurementFrame frame = MakeSingleScalarFrame(0, 0, 1, 512);
    for (std::uint64_t i = 0; i < kTotal; ++i) {
        recorder.Push(frame);
    }
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_EQ(stats.frames_written + stats.frames_dropped, kTotal);
    EXPECT_GT(stats.frames_dropped, 0U);
    EXPECT_GT(stats.frames_written, 0U);
    EXPECT_TRUE(stats.last_error.empty()) << stats.last_error;

    mcap::McapReader reader;
    OpenForRead(reader, Path("drop.mcap"));
    EXPECT_EQ(reader.statistics()->messageCount, stats.frames_written);
    // 丢帧发生在入队侧：落盘帧 sequence 仍 0 基连续
    std::uint64_t index = 0;
    auto view = reader.readMessages();
    for (const mcap::MessageView& message_view : view) {
        EXPECT_EQ(message_view.message.sequence, index);
        ++index;
    }
    EXPECT_TRUE(view.status().ok()) << view.status().message;
    EXPECT_EQ(index, stats.frames_written);
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.5 生命周期
// ----------------------------------------------------------------------------

/// @brief 未 Open：Push 忽略、Stop 安全且幂等（零统计）。
TEST_F(XcpMasterMcapRecorderTest, StopWithoutOpenIsSafeAndIdempotent) {
    tools::McapRecorder recorder;
    EXPECT_FALSE(recorder.Running());
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));  // Open 前 Push 忽略
    const tools::RecorderStats first = recorder.Stop();
    EXPECT_EQ(first.frames_written, 0U);
    EXPECT_EQ(first.frames_dropped, 0U);
    EXPECT_EQ(first.channels_created, 0U);
    EXPECT_TRUE(first.last_error.empty());
    const tools::RecorderStats second = recorder.Stop();
    EXPECT_EQ(second.frames_written, 0U);
    EXPECT_EQ(second.frames_dropped, 0U);
    EXPECT_FALSE(recorder.Running());
}

/// @brief Stop 后迟到 Push 忽略；再次 Stop 幂等且统计不变。
TEST_F(XcpMasterMcapRecorderTest, PushAfterStopIgnoredAndStopIdempotent) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("life.a2l");
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("life.mcap"), desc, error)) << error;
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));
    const tools::RecorderStats first = recorder.Stop();
    EXPECT_EQ(first.frames_written, 1U);
    EXPECT_FALSE(recorder.Running());
    recorder.Push(MakeSingleScalarFrame(0, 0, 2));  // 迟到帧忽略
    const tools::RecorderStats second = recorder.Stop();
    EXPECT_EQ(second.frames_written, 1U);
    EXPECT_EQ(second.frames_dropped, 0U);
    EXPECT_TRUE(second.last_error.empty());
    mcap::McapReader reader;
    OpenForRead(reader, Path("life.mcap"));
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
    reader.close();
}

/// @brief 运行中拒绝重复 Open（不产生第二个文件）。
TEST_F(XcpMasterMcapRecorderTest, OpenWhileRunningRejected) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("run.a2l");
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("run.mcap"), desc, error)) << error;
    EXPECT_TRUE(recorder.Running());
    EXPECT_FALSE(recorder.Open(Path("second.mcap"), desc, error));
    EXPECT_NE(error.find("已在运行"), std::string::npos) << error;
    EXPECT_TRUE(recorder.Running());
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_EQ(stats.frames_written, 1U);
    EXPECT_FALSE(std::filesystem::exists(Path("second.mcap")));
}

/// @brief Stop 后允许再次 Open：新文件、统计清零。
TEST_F(XcpMasterMcapRecorderTest, ReopenAfterStopResetsStats) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("reopen.a2l");
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("first.mcap"), desc, error)) << error;
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));
    recorder.Push(MakeSingleScalarFrame(0, 0, 2));
    EXPECT_EQ(recorder.Stop().frames_written, 2U);
    ASSERT_TRUE(recorder.Open(Path("second.mcap"), desc, error)) << error;
    EXPECT_TRUE(recorder.Running());
    recorder.Push(MakeSingleScalarFrame(0, 0, 3));
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_EQ(stats.frames_written, 1U);
    EXPECT_EQ(stats.frames_dropped, 0U);
    EXPECT_EQ(stats.channels_created, 1U);
    EXPECT_TRUE(stats.last_error.empty());
    mcap::McapReader reader;
    OpenForRead(reader, Path("second.mcap"));
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.6 失败路径
// ----------------------------------------------------------------------------

/// @brief 已存在文件一律拒绝（不覆盖、原字节不动）。
TEST_F(XcpMasterMcapRecorderTest, OpenRejectsExistingFile) {
    const std::string path = Path("dup.mcap");
    const std::string kSentinel = "既有内容，不得覆盖";
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.is_open());
        output << kSentinel;
    }
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("dup.a2l");
    tools::McapRecorder recorder;
    std::string error;
    EXPECT_FALSE(recorder.Open(path, desc, error));
    EXPECT_NE(error.find("已存在"), std::string::npos) << error;
    EXPECT_FALSE(recorder.Running());
    std::ifstream input(path, std::ios::binary);
    const std::string kept((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    EXPECT_EQ(kept, kSentinel);
}

/// @brief 父目录不存在：Open 失败填 error（不建目录、不产文件）。
TEST_F(XcpMasterMcapRecorderTest, OpenFailsOnInvalidDirectory) {
    const std::string path = Path("no_such_subdir/rec.mcap");
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("bad.a2l");
    tools::McapRecorder recorder;
    std::string error;
    EXPECT_FALSE(recorder.Open(path, desc, error));
    EXPECT_NE(error.find("打开 MCAP 录制文件失败"), std::string::npos)
        << error;
    EXPECT_FALSE(recorder.Running());
    EXPECT_FALSE(std::filesystem::exists(path));
}

/// @brief 变量元数据缺失：fail-closed 停录，文件截断无 summary/footer。
TEST_F(XcpMasterMcapRecorderTest, MissingVariableMetaFailsClosed) {
    tools::RecorderDescription desc;  // variables 为空 → 首帧注册必失败
    desc.a2l_path = Path("ghost.a2l");
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("ghost.mcap"), desc, error)) << error;
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_NE(stats.last_error.find("变量元数据缺失"), std::string::npos)
        << stats.last_error;
    EXPECT_EQ(stats.frames_written, 0U);
    EXPECT_EQ(stats.channels_created, 0U);
    EXPECT_FALSE(recorder.Running());
    recorder.Push(MakeSingleScalarFrame(0, 0, 2));  // 错误后 Push 忽略
    // 错误路径 terminate 截断：有头无尾，NoFallbackScan 必失败
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open(Path("ghost.mcap")).ok());
    EXPECT_FALSE(
        reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    EXPECT_FALSE(reader.footer().has_value());
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.7 附件与元数据补充用例
// ----------------------------------------------------------------------------

/// @brief A2L 附件为空：不写 Attachment，metadata 注明 a2l_attached=false。
TEST_F(XcpMasterMcapRecorderTest, EmptyAttachmentSkipped) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeRichMeta("ECU::x", 0));
    desc.a2l_path = Path("empty.a2l");
    desc.a2l_attachment = "";  // 读失败场景
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("empty.mcap"), desc, error)) << error;
    recorder.Push(MakeSingleScalarFrame(0, 0, 1));
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_TRUE(stats.last_error.empty()) << stats.last_error;
    mcap::McapReader reader;
    OpenForRead(reader, Path("empty.mcap"));
    EXPECT_EQ(reader.statistics()->attachmentCount, 0U);
    EXPECT_EQ(reader.statistics()->metadataCount, 1U);
    EXPECT_TRUE(reader.attachmentIndexes().empty());
    const auto& indexes = reader.metadataIndexes();
    ASSERT_EQ(indexes.count("xcp_master.recording"), 1U);
    mcap::Record record{};
    ASSERT_TRUE(mcap::McapReader::ReadRecord(
                    *reader.dataSource(),
                    indexes.find("xcp_master.recording")->second.offset,
                    &record)
                    .ok());
    mcap::Metadata metadata;
    ASSERT_TRUE(mcap::McapReader::ParseMetadata(record, &metadata).ok());
    const nlohmann::json recording =
        nlohmann::json::parse(metadata.metadata.at("json"));
    EXPECT_FALSE(recording["a2l_attached"].get<bool>());
    reader.close();
}

/// @brief 非法 JSON 文本原样字符串嵌入（防御不丢信息）；空文本→null。
TEST_F(XcpMasterMcapRecorderTest, InvalidJsonTextEmbeddedVerbatim) {
    tools::RecorderDescription desc;
    tools::RecordedVariableMeta bad = MakeRichMeta("ECU::bad", 0);
    bad.conversion_json = "也不是 JSON";
    desc.variables.emplace("ECU::bad", bad);
    tools::RecordedVariableMeta empty = MakeRichMeta("ECU::empty", 0);
    empty.conversion_json = "";
    empty.memory_segment_json = "";
    desc.variables.emplace("ECU::empty", empty);
    desc.session_json = "{不是合法 JSON";
    desc.a2l_path = Path("embed.a2l");
    xcp::MeasurementFrame frame;
    frame.daq_list = 0;
    frame.odt = 0;
    frame.samples.push_back(MakeScalar("ECU::bad", std::int64_t{1}, {0x01}));
    frame.samples.push_back(
        MakeScalar("ECU::empty", std::int64_t{2}, {0x02}));
    StampSamples(frame);
    tools::McapRecorder recorder;
    std::string error;
    ASSERT_TRUE(recorder.Open(Path("embed.mcap"), desc, error)) << error;
    recorder.Push(frame);
    const tools::RecorderStats stats = recorder.Stop();
    EXPECT_TRUE(stats.last_error.empty()) << stats.last_error;
    mcap::McapReader reader;
    OpenForRead(reader, Path("embed.mcap"));
    // session 非法 JSON → 原样字符串
    const auto& indexes = reader.metadataIndexes();
    ASSERT_EQ(indexes.count("xcp_master.recording"), 1U);
    mcap::Record record{};
    ASSERT_TRUE(mcap::McapReader::ReadRecord(
                    *reader.dataSource(),
                    indexes.find("xcp_master.recording")->second.offset,
                    &record)
                    .ok());
    mcap::Metadata metadata;
    ASSERT_TRUE(mcap::McapReader::ParseMetadata(record, &metadata).ok());
    const nlohmann::json recording =
        nlohmann::json::parse(metadata.metadata.at("json"));
    ASSERT_TRUE(recording["session"].is_string());
    EXPECT_EQ(recording["session"], "{不是合法 JSON");
    // Schema：非法 conversion → 字符串；空 conversion/memory_segment → null
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 1U);
    const mcap::SchemaPtr schema =
        reader.schema(channels.begin()->second->schemaId);
    ASSERT_NE(schema, nullptr);
    const nlohmann::json doc = nlohmann::json::parse(SchemaText(schema));
    ASSERT_EQ(doc["variables"].size(), 2U);
    ASSERT_TRUE(doc["variables"][0]["conversion"].is_string());
    EXPECT_EQ(doc["variables"][0]["conversion"], "也不是 JSON");
    EXPECT_TRUE(doc["variables"][1]["conversion"].is_null());
    EXPECT_TRUE(doc["variables"][1]["memory_segment"].is_null());
    reader.close();
}

}  // namespace
