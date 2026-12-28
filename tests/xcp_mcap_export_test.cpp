/**
 * @file xcp_mcap_export_test.cpp
 * @brief Foxglove JSON 转换工具单元测试（设计 §8 转换侧）。
 *
 * 覆盖 code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md §8：
 * - 输出 messageEncoding=json、schemaEncoding=jsonschema，topic/
 *   channel metadata/logTime/publishTime/sequence 原样保留；
 * - JSON 物理值与输入一致（标量/数组/字符串/bool），invalid→null，
 *   不输出 raw/error；输出 JSON Schema 结构（类型集合/title/
 *   description/required/items）；
 * - Metadata 与 Attachment 原样复制；非 xcp channel 跳过；
 * - 失败路径：输入不存在/非 MCAP/无 xcp channel/非法 Schema/
 *   输出已存在/无效输出目录/截断输入/坏消息 fail-closed。
 *
 * 实现 TU 约定：mcap 实现由同目标的 mcap_json_convert.cpp 提供
 * （其内定义 MCAP_IMPLEMENTATION），本 TU 仅用声明，不得再定义
 * MCAP_IMPLEMENTATION（否则重复符号/Windows 可见性冲突）。
 * 预定义空的 MCAP_PUBLIC 中和 visibility.hpp 的 dllimport 分支，
 * 保证 Windows 下静态链接同一可执行文件内的实现符号。
 */

// 实现 TU 在 mcap_json_convert.cpp；此处仅声明（见文件头说明）
#define MCAP_PUBLIC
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
#include <utility>
#include <vector>

#include "libxcp/measurement/measurement_sample.hpp"
#include "tools/mcap_export/mcap_json_convert.hpp"
#include "tools/xcp_master/mcap_recorder.hpp"
#include "tools/xcp_master/xcp_daq_frame_codec.hpp"

namespace {

namespace xcp = calmcar::xcp;
namespace tools = calmcar::xcp::tools;

/// @brief 构造标量样本（raw 字节 + 物理值）。
xcp::MeasurementSample MakeScalar(std::string name,
                                  xcp::MeasurementValue value,
                                  xcp::Bytes raw) {
    xcp::MeasurementSample sample;
    sample.name = std::move(name);
    sample.value = std::move(value);
    sample.raw = std::move(raw);
    return sample;
}

/// @brief 按生产端约定把帧时间戳盖到每个样本。
void StampSamples(xcp::MeasurementFrame& frame) {
    for (xcp::MeasurementSample& sample : frame.samples) {
        sample.timestamp = frame.timestamp;
    }
}

/// @brief 单标量 int64 帧（失败路径用例的最小帧）。
xcp::MeasurementFrame MakeSingleFrame(std::uint16_t daq_list,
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

/// @brief 变量元数据（转换器仅消费 name/description/unit/dimensions）。
tools::RecordedVariableMeta MakeMeta(const std::string& name,
                                     std::uint16_t event_channel,
                                     const std::string& description = "",
                                     const std::string& unit = "",
                                     std::vector<std::uint64_t> dimensions =
                                         {}) {
    tools::RecordedVariableMeta meta;
    meta.name = name;
    meta.module_name = "ECU";
    meta.description = description;
    meta.address = 0x40001000ULL;
    meta.data_type = "SLONG";
    meta.element_size_bytes = 4;
    meta.dimensions = std::move(dimensions);
    meta.event_channel = event_channel;
    if (!unit.empty()) {
        meta.conversion_json =
            R"({"kind":"identical","unit":")" + unit + R"("})";
    }
    return meta;
}

/// @brief 字符串 → mcap 字节数组。
std::vector<std::byte> BytesOf(const std::string& text) {
    return std::vector<std::byte>(
        reinterpret_cast<const std::byte*>(text.data()),
        reinterpret_cast<const std::byte*>(text.data() + text.size()));
}

/// @brief Schema 数据字节 → 字符串。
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

/// @brief 用 McapRecorder 生成转换输入文件，返回录制统计。
tools::RecorderStats RecordInput(
    const std::string& path, const tools::RecorderDescription& desc,
    const std::vector<xcp::MeasurementFrame>& frames) {
    tools::McapRecorder recorder;
    std::string error;
    EXPECT_TRUE(recorder.Open(path, desc, error)) << error;
    for (const xcp::MeasurementFrame& frame : frames) {
        recorder.Push(frame);
    }
    return recorder.Stop();
}

/// @brief 回读消息的捕获记录（body 仅 parse_json=true 时有效）。
struct CapturedMessage {
    std::string topic;             ///< 所属 channel topic
    std::uint32_t sequence = 0;    ///< 消息 sequence
    mcap::Timestamp log_time = 0;  ///< logTime（ns）
    mcap::Timestamp publish_time = 0;  ///< publishTime（ns）
    nlohmann::json body;           ///< JSON 消息体（输出文件）
};

/// @brief 顺序回读全部消息；parse_json 时解析消息体为 JSON。
std::vector<CapturedMessage> CollectMessages(const std::string& path,
                                             bool parse_json) {
    std::vector<CapturedMessage> out;
    mcap::McapReader reader;
    const mcap::Status open_status = reader.open(path);
    EXPECT_TRUE(open_status.ok()) << open_status.message;
    if (!open_status.ok()) {
        return out;
    }
    const mcap::Status summary_status =
        reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
    EXPECT_TRUE(summary_status.ok()) << summary_status.message;
    auto view = reader.readMessages();
    for (const mcap::MessageView& message_view : view) {
        CapturedMessage captured;
        captured.topic = message_view.channel->topic;
        captured.sequence = message_view.message.sequence;
        captured.log_time = message_view.message.logTime;
        captured.publish_time = message_view.message.publishTime;
        if (parse_json) {
            captured.body = nlohmann::json::parse(std::string_view(
                reinterpret_cast<const char*>(message_view.message.data),
                static_cast<std::size_t>(message_view.message.dataSize)));
        }
        out.push_back(std::move(captured));
    }
    EXPECT_TRUE(view.status().ok()) << view.status().message;
    reader.close();
    return out;
}

/// @brief 按 topic 分组（保持各 topic 内的消息顺序）。
std::map<std::string, std::vector<CapturedMessage>> GroupByTopic(
    const std::vector<CapturedMessage>& messages) {
    std::map<std::string, std::vector<CapturedMessage>> grouped;
    for (const CapturedMessage& message : messages) {
        grouped[message.topic].push_back(message);
    }
    return grouped;
}

/// @brief 回读各 channel 的 metadata（topic → KeyValueMap）。
std::map<std::string, mcap::KeyValueMap> ReadChannelMetadata(
    const std::string& path) {
    std::map<std::string, mcap::KeyValueMap> out;
    mcap::McapReader reader;
    OpenForRead(reader, path);
    for (const auto& [id, channel] : reader.channels()) {
        out[channel->topic] = channel->metadata;
    }
    reader.close();
    return out;
}

/// @brief 按索引偏移回读 Metadata 记录（值语义，离开 reader 仍有效）。
bool ReadMetadataRecord(const std::string& path, const std::string& name,
                        mcap::Metadata& out) {
    mcap::McapReader reader;
    OpenForRead(reader, path);
    const auto& indexes = reader.metadataIndexes();
    const auto it = indexes.find(name);
    if (it == indexes.end()) {
        return false;
    }
    mcap::Record record{};
    if (!mcap::McapReader::ReadRecord(*reader.dataSource(),
                                      it->second.offset, &record)
             .ok() ||
        record.opcode != mcap::OpCode::Metadata) {
        return false;
    }
    const bool ok = mcap::McapReader::ParseMetadata(record, &out).ok();
    reader.close();
    return ok;
}

/// @brief Attachment 本地拷贝（reader 缓冲失效前复制 data 字节）。
struct AttachmentCopy {
    std::string name;                 ///< 附件名
    std::string media_type;           ///< MIME 类型
    mcap::Timestamp log_time = 0;     ///< logTime
    mcap::Timestamp create_time = 0;  ///< createTime
    std::vector<std::byte> data;      ///< 附件字节
};

/// @brief 按索引偏移回读 Attachment 并拷贝字节。
bool ReadAttachmentCopy(const std::string& path, const std::string& name,
                        AttachmentCopy& out) {
    mcap::McapReader reader;
    OpenForRead(reader, path);
    const auto& indexes = reader.attachmentIndexes();
    const auto it = indexes.find(name);
    if (it == indexes.end()) {
        return false;
    }
    mcap::Record record{};
    if (!mcap::McapReader::ReadRecord(*reader.dataSource(),
                                      it->second.offset, &record)
             .ok() ||
        record.opcode != mcap::OpCode::Attachment) {
        return false;
    }
    mcap::Attachment attachment;
    if (!mcap::McapReader::ParseAttachment(record, &attachment).ok()) {
        return false;
    }
    out.name = attachment.name;
    out.media_type = attachment.mediaType;
    out.log_time = attachment.logTime;
    out.create_time = attachment.createTime;
    out.data.assign(attachment.data, attachment.data + attachment.dataSize);
    reader.close();
    return true;
}

/// @brief 手工构造单 channel MCAP（非法 Schema/非 xcp/坏消息用例）。
void WriteCraftedMcap(const std::string& path,
                      const std::string& schema_encoding,
                      const std::string& schema_data,
                      const std::string& message_encoding,
                      const std::vector<std::byte>& message_bytes) {
    mcap::McapWriter writer;
    mcap::McapWriterOptions options("xcp");
    options.compression = mcap::Compression::None;
    ASSERT_TRUE(writer.open(path, options).ok());
    mcap::Schema schema("event/0/daq/0/odt/0", schema_encoding, schema_data);
    writer.addSchema(schema);
    mcap::Channel channel("event/0/daq/0/odt/0", message_encoding, schema.id);
    writer.addChannel(channel);
    mcap::Message message;
    message.channelId = channel.id;
    message.sequence = 0;
    message.logTime = 1000;
    message.publishTime = 1000;
    message.data = message_bytes.data();
    message.dataSize = message_bytes.size();
    ASSERT_TRUE(writer.write(message).ok());
    writer.close();
}

/// @brief 测试夹具：每用例独占临时目录，结束整体删除。
class XcpMcapExportTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info =
            ::testing::UnitTest::GetInstance()->current_test_info();
        const auto nonce =
            std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        dir_ = std::filesystem::temp_directory_path() /
               ("libxcp-mcap-export-" + std::string(info->name()) + "-" +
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
// §8.1 编码/topic/metadata/时间戳/sequence 保留
// ----------------------------------------------------------------------------

/// @brief 多 channel 转换：身份字段逐项与输入一致。
TEST_F(XcpMcapExportTest, ConvertPreservesChannelAndMessageIdentity) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::speed", MakeMeta("ECU::speed", 1));
    desc.variables.emplace("ECU::temp", MakeMeta("ECU::temp", 2));
    desc.endpoint = "tcp://127.0.0.1:5555";
    desc.a2l_path = Path("id.a2l");
    desc.a2l_attachment = "ASAP2_VERSION 1 71\n";
    std::vector<xcp::MeasurementFrame> frames;
    for (int i = 0; i < 2; ++i) {
        xcp::MeasurementFrame frame = MakeSingleFrame(0, 0, 10 + i);
        frame.samples[0].name = "ECU::speed";
        frames.push_back(frame);
    }
    xcp::MeasurementFrame odt1 = MakeSingleFrame(0, 1, 30);
    odt1.samples[0].name = "ECU::speed";
    frames.push_back(odt1);
    for (int i = 0; i < 2; ++i) {
        xcp::MeasurementFrame frame = MakeSingleFrame(1, 0, -40 - i);
        frame.samples[0].name = "ECU::temp";
        frames.push_back(frame);
    }
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, frames).frames_written,
              frames.size());
    const auto input_messages = CollectMessages(Path("in.mcap"), false);
    const auto input_metadata = ReadChannelMetadata(Path("in.mcap"));
    ASSERT_EQ(input_messages.size(), frames.size());

    std::string error = "哨兵";
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                            Path("out.mcap"), error))
        << error;
    EXPECT_TRUE(error.empty());

    mcap::McapReader reader;
    OpenForRead(reader, Path("out.mcap"));
    ASSERT_TRUE(reader.header().has_value());
    EXPECT_EQ(reader.header()->profile, "xcp");
    ASSERT_TRUE(reader.statistics().has_value());
    EXPECT_EQ(reader.statistics()->messageCount, frames.size());
    EXPECT_EQ(reader.statistics()->channelCount, 3U);
    EXPECT_EQ(reader.statistics()->schemaCount, 3U);
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 3U);
    for (const auto& [id, channel] : channels) {
        EXPECT_EQ(channel->messageEncoding, "json") << channel->topic;
        EXPECT_EQ(channel->metadata, input_metadata.at(channel->topic))
            << channel->topic;
        const mcap::SchemaPtr schema = reader.schema(channel->schemaId);
        ASSERT_NE(schema, nullptr);
        EXPECT_EQ(schema->name, channel->topic);
        EXPECT_EQ(schema->encoding, "jsonschema");
    }
    reader.close();

    // 逐 topic 比对 sequence/logTime/publishTime 序列
    const auto input_by_topic = GroupByTopic(input_messages);
    const auto output_by_topic =
        GroupByTopic(CollectMessages(Path("out.mcap"), true));
    ASSERT_EQ(input_by_topic.size(), output_by_topic.size());
    for (const auto& [topic, input_series] : input_by_topic) {
        const auto it = output_by_topic.find(topic);
        ASSERT_NE(it, output_by_topic.end()) << topic;
        ASSERT_EQ(it->second.size(), input_series.size()) << topic;
        for (std::size_t i = 0; i < input_series.size(); ++i) {
            EXPECT_EQ(it->second[i].sequence, input_series[i].sequence)
                << topic << " 消息 " << i;
            EXPECT_EQ(it->second[i].log_time, input_series[i].log_time)
                << topic << " 消息 " << i;
            EXPECT_EQ(it->second[i].publish_time,
                      input_series[i].publish_time)
                << topic << " 消息 " << i;
        }
    }
}

// ----------------------------------------------------------------------------
// §8.2 JSON 物理值一致（标量/数组/字符串/bool）、invalid→null
// ----------------------------------------------------------------------------

/// @brief 全类型物理值逐消息精确比对；invalid→null；无 raw/error 键。
TEST_F(XcpMcapExportTest, ConvertPhysicalValuesMatchInput) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::i64", MakeMeta("ECU::i64", 0));
    desc.variables.emplace("ECU::u64", MakeMeta("ECU::u64", 0));
    desc.variables.emplace("ECU::f64", MakeMeta("ECU::f64", 0));
    desc.variables.emplace("ECU::flag", MakeMeta("ECU::flag", 0));
    desc.variables.emplace("ECU::text", MakeMeta("ECU::text", 0));
    desc.variables.emplace("ECU::arr",
                           MakeMeta("ECU::arr", 0, "", "", {5}));
    desc.variables.emplace("ECU::bad", MakeMeta("ECU::bad", 0));
    desc.a2l_path = Path("value.a2l");

    xcp::MeasurementFrame frame1;
    frame1.daq_list = 0;
    frame1.odt = 0;
    frame1.timestamp = std::chrono::nanoseconds{1000};
    frame1.samples.push_back(
        MakeScalar("ECU::i64", std::int64_t{-9876543210LL},
                   {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}));
    frame1.samples.push_back(
        MakeScalar("ECU::u64", std::uint64_t{0xFFFFFFFFFFFFFFFFULL},
                   {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}));
    frame1.samples.push_back(MakeScalar("ECU::f64", 3.141592653589793,
                                        {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0xF0, 0x3F}));
    frame1.samples.push_back(MakeScalar("ECU::flag", true, {0x01}));
    frame1.samples.push_back(MakeScalar("ECU::text",
                                        std::string("你好, XCP"),
                                        {0x01, 0x02}));
    xcp::MeasurementSample array;
    array.name = "ECU::arr";
    array.is_array = true;
    array.raw = {0x01, 0x02, 0x03, 0x04};
    array.elements = {std::int64_t{-1}, std::uint64_t{2}, 0.25, false,
                      std::string("元素")};
    frame1.samples.push_back(array);
    xcp::MeasurementSample invalid;
    invalid.name = "ECU::bad";
    invalid.valid = false;
    invalid.error = "换算失败: 超出物理范围";
    invalid.raw = {0xAA};
    frame1.samples.push_back(invalid);
    StampSamples(frame1);

    xcp::MeasurementFrame frame2 = frame1;
    frame2.timestamp = std::chrono::nanoseconds{2000};
    frame2.samples[0].value = std::int64_t{42};
    frame2.samples[1].value = std::uint64_t{0};
    frame2.samples[2].value = -0.5;
    frame2.samples[3].value = false;
    frame2.samples[4].value = std::string("");
    frame2.samples[5].elements.clear();  // 空数组
    StampSamples(frame2);

    ASSERT_EQ(
        RecordInput(Path("in.mcap"), desc, {frame1, frame2}).frames_written,
        2U);
    std::string error;
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                            Path("out.mcap"), error))
        << error;
    const auto messages = CollectMessages(Path("out.mcap"), true);
    ASSERT_EQ(messages.size(), 2U);

    const nlohmann::json kExpected1 = {
        {"ECU::i64", std::int64_t{-9876543210LL}},
        {"ECU::u64", std::uint64_t{0xFFFFFFFFFFFFFFFFULL}},
        {"ECU::f64", 3.141592653589793},
        {"ECU::flag", true},
        {"ECU::text", "你好, XCP"},
        {"ECU::arr", nlohmann::json::array({std::int64_t{-1},
                                            std::uint64_t{2}, 0.25, false,
                                            "元素"})},
        {"ECU::bad", nullptr}};
    const nlohmann::json kExpected2 = {
        {"ECU::i64", 42},
        {"ECU::u64", 0},
        {"ECU::f64", -0.5},
        {"ECU::flag", false},
        {"ECU::text", ""},
        {"ECU::arr", nlohmann::json::array()},
        {"ECU::bad", nullptr}};
    EXPECT_EQ(messages[0].body, kExpected1);
    EXPECT_EQ(messages[1].body, kExpected2);
    for (const CapturedMessage& message : messages) {
        EXPECT_EQ(message.body.size(), 7U);
        EXPECT_FALSE(message.body.contains("raw"));
        EXPECT_FALSE(message.body.contains("error"));
        EXPECT_TRUE(message.body["ECU::bad"].is_null());
    }
}

// ----------------------------------------------------------------------------
// §8.2 输出 JSON Schema 结构
// ----------------------------------------------------------------------------

/// @brief jsonschema：单一字符串 type/title/description 拼接/required/items。
TEST_F(XcpMcapExportTest, ConvertOutputJsonSchemaStructure) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::speed",
                           MakeMeta("ECU::speed", 0, "发动机转速", "rpm"));
    desc.variables.emplace("ECU::volt", MakeMeta("ECU::volt", 0, "", "V"));
    // note 的物理值为字符串：元数据须声明 STRING，推断才得 string
    // （类型按 A2L 元数据推断，不按运行时值——设计决策）。
    tools::RecordedVariableMeta note = MakeMeta("ECU::note", 0, "备注");
    note.data_type = "STRING";
    desc.variables.emplace("ECU::note", note);
    desc.variables.emplace("ECU::plain", MakeMeta("ECU::plain", 0));
    desc.variables.emplace("ECU::arr",
                           MakeMeta("ECU::arr", 0, "数组", "m", {3}));
    desc.a2l_path = Path("schema.a2l");
    // 数组元素按元素类型推断；嵌套维度的 items 仍为单一字符串类型。
    tools::RecordedVariableMeta matrix =
        MakeMeta("ECU::matrix", 0, "矩阵", "", {2, 2});
    matrix.data_type = "ulong";
    desc.variables.emplace("ECU::matrix", matrix);
    tools::RecordedVariableMeta flags =
        MakeMeta("ECU::flags", 0, "标志", "", {2});
    flags.data_type = "BOOLEAN";
    desc.variables.emplace("ECU::flags", flags);
    tools::RecordedVariableMeta words =
        MakeMeta("ECU::words", 0, "词表", "", {2});
    words.data_type = "ULONG";
    words.conversion_json = R"({"kind":"tabverb","unit":""})";
    desc.variables.emplace("ECU::words", words);
    tools::RecordedVariableMeta states =
        MakeMeta("ECU::states", 0, "状态名", "state");
    states.conversion_json = R"({"kind":"TabVerb","unit":"state"})";
    desc.variables.emplace("ECU::states", states);
    xcp::MeasurementFrame frame;
    frame.daq_list = 0;
    frame.odt = 0;
    frame.samples.push_back(MakeScalar("ECU::speed", std::int64_t{1},
                                       {0x01}));
    frame.samples.push_back(
        MakeScalar("ECU::volt", std::int64_t{2}, {0x02}));
    frame.samples.push_back(
        MakeScalar("ECU::note", std::string("n"), {0x03}));
    frame.samples.push_back(
        MakeScalar("ECU::plain", std::int64_t{3}, {0x04}));
    xcp::MeasurementSample array;
    array.name = "ECU::arr";
    array.is_array = true;
    array.raw = {0x01, 0x02, 0x03};
    array.elements = {std::int64_t{1}, std::int64_t{2}, std::int64_t{3}};
    frame.samples.push_back(array);
    auto push_array = [&frame](std::string name, xcp::Bytes raw,
                               std::vector<xcp::MeasurementValue> elements) {
        xcp::MeasurementSample sample;
        sample.name = std::move(name);
        sample.is_array = true;
        sample.raw = std::move(raw);
        sample.elements = std::move(elements);
        frame.samples.push_back(std::move(sample));
    };
    push_array("ECU::matrix", {0x01, 0x02, 0x03, 0x04},
               {std::int64_t{0x100000001LL},
                std::uint64_t{0xFFFFFFFFFFFFFFFFULL}, 1.5, -2.0});
    push_array("ECU::flags", {0x01, 0x00},
               {std::string("ON"), std::string("OFF")});
    push_array("ECU::words", {0x10, 0x11}, {std::string("前进"), "R"});
    frame.samples.push_back(
        MakeScalar("ECU::states", std::string("ready"), {0x01}));
    StampSamples(frame);
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, {frame}).frames_written,
              1U);
    std::string error;
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                            Path("out.mcap"), error))
        << error;

    mcap::McapReader reader;
    OpenForRead(reader, Path("out.mcap"));
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 1U);
    const mcap::ChannelPtr channel = channels.begin()->second;
    const mcap::SchemaPtr schema = reader.schema(channel->schemaId);
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(schema->encoding, "jsonschema");
    const nlohmann::json doc = nlohmann::json::parse(SchemaText(schema));
    EXPECT_EQ(doc["type"], "object");
    const std::vector<std::string> kNames = {
        "ECU::speed", "ECU::volt", "ECU::note", "ECU::plain",
        "ECU::arr", "ECU::matrix", "ECU::flags", "ECU::words",
        "ECU::states"};
    EXPECT_EQ(doc["required"], kNames);
    ASSERT_TRUE(doc["properties"].is_object());
    EXPECT_EQ(doc["properties"].size(), kNames.size());
    const std::map<std::string, std::string> kScalarTypes = {
        {"ECU::speed", "number"}, {"ECU::volt", "number"},
        {"ECU::note", "string"}, {"ECU::plain", "number"},
        {"ECU::arr", "array"}, {"ECU::matrix", "array"},
        {"ECU::flags", "array"}, {"ECU::words", "array"},
        {"ECU::states", "string"}};
    const std::map<std::string, std::string> kDescriptions = {
        {"ECU::speed", "发动机转速 [rpm]"},
        {"ECU::volt", "[V]"},
        {"ECU::note", "备注"},
        {"ECU::plain", ""},
        {"ECU::arr", "数组 [m]"},
        {"ECU::matrix", "矩阵"},
        {"ECU::flags", "标志"},
        {"ECU::words", "词表"},
        {"ECU::states", "状态名 [state]"}};
    for (const std::string& name : kNames) {
        ASSERT_TRUE(doc["properties"].contains(name)) << name;
        const nlohmann::json& property = doc["properties"][name];
        ASSERT_TRUE(property["type"].is_string()) << name;
        // Foxglove 仅接受单一字符串 type；64 位数统一 number，不声明 null，
        // 这里同时校验各 property/items 的具体类型，避免任意标量类型蒙混。
        const std::string& advertised =
            property["type"].get_ref<const std::string&>();
        EXPECT_EQ(advertised, kScalarTypes.at(name)) << name;
        EXPECT_EQ(property["title"], name) << name;
        EXPECT_EQ(property["description"], kDescriptions.at(name)) << name;
        if (name == "ECU::arr") {
            ASSERT_TRUE(property.contains("items")) << name;
            EXPECT_EQ(property["items"]["type"], "number") << name;
        } else if (name == "ECU::matrix") {
            ASSERT_TRUE(property.contains("items")) << name;
            EXPECT_EQ(property["items"]["type"], "number") << name;
        } else if (name == "ECU::flags") {
            ASSERT_TRUE(property.contains("items")) << name;
            EXPECT_EQ(property["items"]["type"], "boolean") << name;
        } else if (name == "ECU::words") {
            ASSERT_TRUE(property.contains("items")) << name;
            EXPECT_EQ(property["items"]["type"], "string") << name;
        } else {
            EXPECT_FALSE(property.contains("items")) << name;
        }
    }
    reader.close();
}

/// @brief 大小写不敏感的 STRING/BOOLEAN/tabverb 推断，其余（含缺失/未知）为 number。
TEST_F(XcpMcapExportTest, ConvertTextualJsonSchemaTypes) {
    tools::RecorderDescription desc;
    struct TypeCase {
        std::string name;             ///< 变量名
        std::string data_type;        ///< 录制元数据中的数据类型
        std::string conversion_kind;  ///< 换算类型（可空或为 tabverb）
        std::string value;            ///< 标量物理值（string 或 boolean）
        bool is_boolean;              ///< 值类别（string/boolean）
        std::string expected_type;    ///< 输出单一类型
    };
    const std::vector<TypeCase> cases = {
        {"ECU::upper_string", "STRING", "", "text", false, "string"},
        {"ECU::lower_string", "string", "", "text", false, "string"},
        {"ECU::upper_boolean", "BOOLEAN", "", "true", true, "boolean"},
        {"ECU::lower_boolean", "boolean", "identical", "false", true,
         "boolean"},
        {"ECU::tabverb_signed", "", "tabverb", "byte", false, "string"},
        {"ECU::tabverb_mixed", "ULONG", "TabVerb", "16 位有符号", false,
         "string"},
        {"ECU::tabverb_overrides_bool", "BOOLEAN", "tabverb", "打开", false,
         "string"},
        {"ECU::tabular_not_tabverb", "", "tabular", "0.5", false, "number"},
        {"ECU::unknown_double", "double", "", "2.5", false, "number"},
        {"ECU::missing_scalar", "", "", "-17", false, "number"},
        {"ECU::integer_u64", "ULONG", "", "4294967296", false, "number"},
    };
    xcp::MeasurementFrame frame;
    frame.daq_list = 0;
    frame.odt = 0;
    for (const TypeCase& item : cases) {
        tools::RecordedVariableMeta meta = MakeMeta(item.name, 0);
        meta.data_type = item.data_type;
        if (item.conversion_kind == "tabverb" ||
            item.conversion_kind == "TabVerb") {
            meta.conversion_json = R"({"kind":")" + item.conversion_kind +
                                   R"(","unit":""})";
        } else {
            meta.conversion_json.clear();
        }
        desc.variables.emplace(item.name, meta);
        if (item.is_boolean) {
            frame.samples.push_back(MakeScalar(
                item.name, item.value == "true", {0x01}));
        } else if (item.value == "4294967296") {
            frame.samples.push_back(MakeScalar(
                item.name, std::uint64_t{4294967296ULL},
                {0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00}));
        } else if (item.expected_type == "number") {
            frame.samples.push_back(MakeScalar(
                item.name, std::stod(item.value), {0x01}));
        } else {
            frame.samples.push_back(MakeScalar(
                item.name, item.value, {0x02}));
        }
    }
    StampSamples(frame);
    desc.a2l_path = Path("types.a2l");
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, {frame}).frames_written,
              1U);
    std::string error;
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                            Path("out.mcap"), error))
        << error;
    mcap::McapReader reader;
    OpenForRead(reader, Path("out.mcap"));
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 1U);
    const mcap::SchemaPtr schema =
        reader.schema(channels.begin()->second->schemaId);
    ASSERT_NE(schema, nullptr);
    const nlohmann::json doc = nlohmann::json::parse(SchemaText(schema));
    for (const TypeCase& item : cases) {
        const nlohmann::json& property = doc["properties"][item.name];
        EXPECT_TRUE(property["type"].is_string()) << item.name;
        EXPECT_EQ(property["type"], item.expected_type) << item.name;
        EXPECT_FALSE(property.contains("items")) << item.name;
    }
    reader.close();
    // Schema 类型只描述正常值域；含 STRING/BOOLEAN/unknown 的物理值不变。
    const auto messages = CollectMessages(Path("out.mcap"), true);
    ASSERT_EQ(messages.size(), 1U);
    for (const TypeCase& item : cases) {
        ASSERT_TRUE(messages[0].body.contains(item.name)) << item.name;
        if (item.is_boolean) {
            EXPECT_EQ(messages[0].body[item.name], item.value == "true")
                << item.name;
        } else if (item.value == "4294967296") {
            EXPECT_EQ(messages[0].body[item.name], std::uint64_t{4294967296ULL})
                << item.name;
        } else if (item.expected_type == "number") {
            EXPECT_EQ(messages[0].body[item.name].get<double>(),
                      std::stod(item.value))
                << item.name;
        } else {
            EXPECT_EQ(messages[0].body[item.name], item.value)
                << item.name;
        }
    }
}

// ----------------------------------------------------------------------------
// §8.3 Metadata 与 Attachment 原样复制
// ----------------------------------------------------------------------------

/// @brief 转换前后 Metadata JSON 与 Attachment 字节/字段完全一致。
TEST_F(XcpMcapExportTest, ConvertCopiesMetadataAndAttachment) {
    const std::string kA2lText =
        "ASAP2_VERSION 1 71\n"
        "/begin PROJECT demo \"中文附件内容\"\n"
        "/end PROJECT\n";
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeMeta("ECU::x", 0));
    desc.endpoint = "udp://0.0.0.0:5555";
    desc.a2l_path = Path("copy.a2l");
    desc.session_json = R"({"max_dto":8,"byte_order":"MsbLast"})";
    desc.a2l_attachment = kA2lText;
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, {MakeSingleFrame(0, 0, 1)})
                  .frames_written,
              1U);
    std::string error;
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                            Path("out.mcap"), error))
        << error;

    mcap::Metadata input_metadata;
    mcap::Metadata output_metadata;
    ASSERT_TRUE(
        ReadMetadataRecord(Path("in.mcap"), "xcp_master.recording",
                           input_metadata));
    ASSERT_TRUE(
        ReadMetadataRecord(Path("out.mcap"), "xcp_master.recording",
                           output_metadata));
    EXPECT_EQ(input_metadata.name, output_metadata.name);
    EXPECT_EQ(input_metadata.metadata, output_metadata.metadata);

    AttachmentCopy input_attachment;
    AttachmentCopy output_attachment;
    ASSERT_TRUE(
        ReadAttachmentCopy(Path("in.mcap"), "copy.a2l", input_attachment));
    ASSERT_TRUE(
        ReadAttachmentCopy(Path("out.mcap"), "copy.a2l", output_attachment));
    EXPECT_EQ(input_attachment.name, output_attachment.name);
    EXPECT_EQ(input_attachment.media_type, output_attachment.media_type);
    EXPECT_EQ(input_attachment.log_time, output_attachment.log_time);
    EXPECT_EQ(input_attachment.create_time, output_attachment.create_time);
    EXPECT_EQ(input_attachment.data, output_attachment.data);
    EXPECT_EQ(output_attachment.data, BytesOf(kA2lText));

    mcap::McapReader reader;
    OpenForRead(reader, Path("out.mcap"));
    EXPECT_EQ(reader.statistics()->metadataCount, 1U);
    EXPECT_EQ(reader.statistics()->attachmentCount, 1U);
    reader.close();
}

// ----------------------------------------------------------------------------
// §8.4 失败路径
// ----------------------------------------------------------------------------

/// @brief 输入不存在：false + 中文 error，不产生输出。
TEST_F(XcpMcapExportTest, ConvertRejectsMissingInput) {
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("missing.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_NE(error.find("无法打开输入 MCAP"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(Path("out.mcap")));
}

/// @brief 非 MCAP 文件（magic 不符）：false + error，不产生输出。
TEST_F(XcpMcapExportTest, ConvertRejectsNonMcapInput) {
    {
        std::ofstream output(Path("text.mcap"),
                             std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.is_open());
        output << "这不是 MCAP 文件，只是一段普通文本。";
    }
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("text.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_NE(error.find("无法打开输入 MCAP"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(Path("out.mcap")));
}

/// @brief 无 xcp-daq-frame channel：false + error，不产生输出。
TEST_F(XcpMcapExportTest, ConvertRejectsNoXcpChannel) {
    WriteCraftedMcap(Path("plain.mcap"), "jsonschema", "{}", "json",
                     BytesOf("{}"));
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("plain.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_NE(error.find("无 xcp-daq-frame channel"), std::string::npos)
        << error;
    EXPECT_FALSE(std::filesystem::exists(Path("out.mcap")));
}

/// @brief 输出已存在：拒绝覆盖，原字节不动。
TEST_F(XcpMcapExportTest, ConvertRejectsExistingOutput) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeMeta("ECU::x", 0));
    desc.a2l_path = Path("dup.a2l");
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, {MakeSingleFrame(0, 0, 1)})
                  .frames_written,
              1U);
    const std::string kSentinel = "既有输出，不得覆盖";
    {
        std::ofstream output(Path("out.mcap"),
                             std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.is_open());
        output << kSentinel;
    }
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_NE(error.find("输出文件已存在"), std::string::npos) << error;
    std::ifstream input(Path("out.mcap"), std::ios::binary);
    const std::string kept((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    EXPECT_EQ(kept, kSentinel);
}

/// @brief 非法 Schema（坏 JSON/缺 variables/重名/缺 name）：
///        打开输出前即失败，不产生输出文件。
TEST_F(XcpMcapExportTest, ConvertRejectsInvalidSchema) {
    const std::vector<std::byte> frame_bytes =
        tools::EncodeXcpDaqFrame(MakeSingleFrame(0, 0, 1));
    const std::vector<std::pair<std::string, std::string>> kCases = {
        {"{bad json", "Schema JSON 解析失败"},
        {"{}", "Schema 缺少 variables 数组"},
        {R"({"variables":[{"name":"x"},{"name":"x"}]})",
         "Schema 变量名重复"},
        {R"({"variables":[{}]})", "缺少字符串 name"}};
    int index = 0;
    for (const auto& [schema_text, fragment] : kCases) {
        const std::string input_path =
            Path("bad_schema_" + std::to_string(index) + ".mcap");
        const std::string output_path =
            Path("bad_schema_" + std::to_string(index) + "_out.mcap");
        WriteCraftedMcap(input_path, "json", schema_text, "xcp-daq-frame",
                         frame_bytes);
        std::string error;
        EXPECT_FALSE(tools::ConvertXcpMcapToJson(input_path, output_path,
                                                 error))
            << "用例 " << index;
        EXPECT_NE(error.find(fragment), std::string::npos)
            << "用例 " << index << ": " << error;
        EXPECT_FALSE(std::filesystem::exists(output_path))
            << "用例 " << index;
        ++index;
    }
}

/// @brief 截断输入（chunk 中部切断）：false，输出不存在或非有效文件。
TEST_F(XcpMcapExportTest, ConvertTruncatedInputFailsClosed) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeMeta("ECU::x", 0));
    desc.a2l_path = Path("trunc.a2l");
    std::vector<xcp::MeasurementFrame> frames;
    frames.reserve(300);
    for (int i = 0; i < 300; ++i) {
        frames.push_back(MakeSingleFrame(0, 0, i, 1024));
    }
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, frames).frames_written,
              frames.size());
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(Path("in.mcap"), ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_GT(file_size, 4096U);
    // 切在 chunk 记录中部：回退扫描必遇坏记录
    std::filesystem::resize_file(Path("in.mcap"), file_size / 2, ec);
    ASSERT_FALSE(ec) << ec.message();
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_FALSE(error.empty());
    if (std::filesystem::exists(Path("out.mcap"))) {
        // 若输出已打开则必须 terminate 截断：无 summary/footer；
        // 若仅剩 magic+Header 低于 reader 最小长度则 open 直接失败，
        // 同样属于「截断非有效文件」
        mcap::McapReader reader;
        const auto open_status = reader.open(Path("out.mcap"));
        if (open_status.ok()) {
            EXPECT_FALSE(
                reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan)
                    .ok());
            EXPECT_FALSE(reader.footer().has_value());
            reader.close();
        } else {
            EXPECT_EQ(open_status.code, mcap::StatusCode::FileTooSmall)
                << open_status.message;
        }
    }
}

/// @brief 坏消息（非法帧字节）：解码 fail-closed，输出截断非有效文件。
TEST_F(XcpMcapExportTest, ConvertBadMessageTerminatesOutput) {
    WriteCraftedMcap(Path("in.mcap"), "json",
                     R"({"variables":[{"name":"ECU::x"}]})",
                     "xcp-daq-frame", {std::byte{0xFF}, std::byte{0xFF},
                                       std::byte{0xFF}});
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(Path("in.mcap"),
                                             Path("out.mcap"), error));
    EXPECT_NE(error.find("消息"), std::string::npos) << error;
    ASSERT_TRUE(std::filesystem::exists(Path("out.mcap")));
    // terminate 丢弃未落盘的 chunk 缓冲：输出可能仅剩 magic+Header
    // （42 字节），小于 reader 最小长度（MinHeaderLength 25 +
    // FooterLength 37 = 62 字节）→ open 直接 FileTooSmall。
    // 两种形态都满足「截断非有效文件」（设计 §7 fail-closed）。
    mcap::McapReader reader;
    const auto open_status = reader.open(Path("out.mcap"));
    if (open_status.ok()) {
        EXPECT_FALSE(
            reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
        EXPECT_FALSE(reader.footer().has_value());
        reader.close();
    } else {
        EXPECT_EQ(open_status.code, mcap::StatusCode::FileTooSmall)
            << open_status.message;
    }
}

/// @brief 无效输出目录：false + error，不产生输出。
TEST_F(XcpMcapExportTest, ConvertRejectsInvalidOutputDirectory) {
    tools::RecorderDescription desc;
    desc.variables.emplace("ECU::x", MakeMeta("ECU::x", 0));
    desc.a2l_path = Path("dir.a2l");
    ASSERT_EQ(RecordInput(Path("in.mcap"), desc, {MakeSingleFrame(0, 0, 1)})
                  .frames_written,
              1U);
    std::string error;
    EXPECT_FALSE(tools::ConvertXcpMcapToJson(
        Path("in.mcap"), Path("no_such_subdir/out.mcap"), error));
    EXPECT_NE(error.find("无法创建输出 MCAP"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(Path("no_such_subdir/out.mcap")));
}

// ----------------------------------------------------------------------------
// §8 补充：混合文件中非 xcp channel 跳过
// ----------------------------------------------------------------------------

/// @brief xcp + 非 xcp 混合输入：仅转换 xcp channel，其余跳过。
TEST_F(XcpMcapExportTest, ConvertSkipsNonXcpChannels) {
    const std::vector<std::byte> frame_bytes =
        tools::EncodeXcpDaqFrame(MakeSingleFrame(0, 0, 7));
    mcap::McapWriter writer;
    mcap::McapWriterOptions options("xcp");
    options.compression = mcap::Compression::None;
    ASSERT_TRUE(writer.open(Path("mixed.mcap"), options).ok());
    mcap::Schema xcp_schema("event/0/daq/0/odt/0", "json",
                            R"({"variables":[{"name":"ECU::x"}]})");
    writer.addSchema(xcp_schema);
    mcap::Channel xcp_channel("event/0/daq/0/odt/0", "xcp-daq-frame",
                              xcp_schema.id);
    writer.addChannel(xcp_channel);
    mcap::Schema other_schema("other/topic", "jsonschema", "{}");
    writer.addSchema(other_schema);
    mcap::Channel other_channel("other/topic", "json", other_schema.id);
    writer.addChannel(other_channel);
    mcap::Message message;
    message.channelId = xcp_channel.id;
    message.sequence = 0;
    message.logTime = 1000;
    message.publishTime = 1000;
    message.data = frame_bytes.data();
    message.dataSize = frame_bytes.size();
    ASSERT_TRUE(writer.write(message).ok());
    const std::vector<std::byte> other_bytes = BytesOf("{\"y\":1}");
    message.channelId = other_channel.id;
    message.data = other_bytes.data();
    message.dataSize = other_bytes.size();
    ASSERT_TRUE(writer.write(message).ok());
    writer.close();

    std::string error;
    ASSERT_TRUE(tools::ConvertXcpMcapToJson(Path("mixed.mcap"),
                                            Path("out.mcap"), error))
        << error;
    mcap::McapReader reader;
    OpenForRead(reader, Path("out.mcap"));
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
    const auto channels = reader.channels();
    ASSERT_EQ(channels.size(), 1U);
    EXPECT_EQ(channels.begin()->second->topic, "event/0/daq/0/odt/0");
    reader.close();
    const auto messages = CollectMessages(Path("out.mcap"), true);
    ASSERT_EQ(messages.size(), 1U);
    const nlohmann::json kExpected = {{"ECU::x", 7}};
    EXPECT_EQ(messages[0].body, kExpected);
}

}  // namespace
