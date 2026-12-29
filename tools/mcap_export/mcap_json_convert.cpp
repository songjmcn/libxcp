/**
 * @file mcap_json_convert.cpp
 * @brief xcp-daq-frame 录制 MCAP → Foxglove JSON 编码 MCAP 转换实现。
 *
 * 实现设计文档 §6.2 转换规则（仅物理值、精简输出）：
 * - 仅处理 messageEncoding=="xcp-daq-frame" 的 channel；
 * - 输出 topic/Channel.metadata 不变、messageEncoding=json、
 *   Schema encoding=jsonschema（扁平物理值对象的 JSON Schema）；
 * - 逐消息 DecodeXcpDaqFrame → 扁平 JSON {变量名: 物理值}，
 *   invalid 样本 → null，不输出 raw/error/帧头字段；
 * - logTime/publishTime/sequence 原样保留；
 * - Metadata/Attachment 原样复制（保留溯源）；
 * - 任一失败 → writer.terminate() 截断（不产出带 footer 的半截文件）
 *   并填中文 error；成功 close 写 summary/footer 并向 stderr 报统计。
 *
 * 本 TU 是 xcp_mcap_export 唯一的 MCAP_IMPLEMENTATION 翻译单元；
 * MCAP_COMPRESSION_NO_LZ4 / MCAP_COMPRESSION_NO_ZSTD 由 mcap::headers
 * 目标传播（零压缩第三方依赖，录制与转换均不压缩）。
 */

#define MCAP_IMPLEMENTATION
#include <mcap/mcap.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "tools/xcp_master/xcp_daq_frame_codec.hpp"

namespace calmcar::xcp::tools {
namespace {

/// @brief 输入 channel 的消息编码标识（设计 §4.1，自定义二进制帧）。
constexpr std::string_view kXcpDaqFrameEncoding = "xcp-daq-frame";
/// @brief 输出消息编码：Foxglove 原生可识别的 JSON。
constexpr std::string_view kJsonEncoding = "json";
/// @brief 输出 Schema 编码：JSON Schema。
constexpr std::string_view kJsonSchemaEncoding = "jsonschema";
/// @brief 录制/转换统一的 MCAP profile（设计 §3.3/§6.2）。
constexpr std::string_view kMcapProfile = "xcp";

/// @brief 从输入 Schema 提取的单个变量展示元数据（输出 JSON Schema 用）。
struct VariableSchemaMeta {
    std::string name;         ///< 规范名 module::name（JSON 键/解码键序）
    std::string description;  ///< A2L 描述（可空）
    std::string unit;         ///< 换算单位（可空，取自 conversion.unit）
    bool is_array = false;    ///< dimensions 非空 → 数组变量
    std::string data_type;    ///< 录制 Schema 的 data_type（可空，未知按 number）
    std::string conversion_kind;  ///< 录制 Schema 的 conversion.kind（可空）
};

/// @brief 单个 xcp 输入 channel 的转换计划（输入信息 + 输出注册结果）。
struct XcpChannelPlan {
    mcap::ChannelPtr input;  ///< 输入 Channel（topic/metadata 来源）
    /// Schema 变量元数据（顺序即键序）
    std::vector<VariableSchemaMeta> variables;
    std::vector<std::string> names;  ///< 变量名顺序（解码入参）
    /// 输出 Schema id（addSchema 生成）
    mcap::SchemaId output_schema_id = 0;
    /// 输出 Channel id（addChannel 生成）
    mcap::ChannelId output_channel_id = 0;
    /// 本 channel 已处理消息数（错误定位用）
    std::uint64_t message_count = 0;
};

/**
 * @brief 解析输入 channel 的 Schema JSON，提取变量顺序与展示元数据。
 * @param schema 输入 Schema（可为空指针 → 失败）。
 * @param topic 输入 channel topic（错误上下文）。
 * @param variables 输出变量元数据列表（顺序 = Schema variables 顺序）。
 * @param error 失败时填中文原因。
 * @return 仅当 Schema 存在、JSON 合法且 variables 为对象数组（每项含
 *         字符串 name、无重名）时返回 true。
 * @details description/unit/dimensions 为可选字段，缺失按空处理；
 *          变量顺序即解码键序（设计 §4.2），重名会导致 JSON 键覆盖，
 *          故 fail-closed 拒绝。
 */
bool ParseInputSchema(const mcap::SchemaPtr& schema, const std::string& topic,
                      std::vector<VariableSchemaMeta>& variables,
                      std::string& error) {
    if (!schema) {
        error = "channel " + topic + " 缺少 Schema，无法确定变量名顺序";
        return false;
    }
    if (schema->data.empty()) {
        error = "channel " + topic + " Schema 数据为空";
        return false;
    }
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(std::string_view(
            reinterpret_cast<const char*>(schema->data.data()),
            schema->data.size()));
    } catch (const nlohmann::json::exception& e) {
        error = "channel " + topic + " Schema JSON 解析失败: " + e.what();
        return false;
    }
    if (!doc.is_object() || !doc.contains("variables") ||
        !doc["variables"].is_array()) {
        error = "channel " + topic + " Schema 缺少 variables 数组";
        return false;
    }
    std::unordered_set<std::string> seen_names;
    for (const auto& variable : doc["variables"]) {
        if (!variable.is_object() || !variable.contains("name") ||
            !variable["name"].is_string()) {
            error = "channel " + topic +
                    " Schema variables 元素缺少字符串 name";
            return false;
        }
        VariableSchemaMeta meta;
        meta.name = variable["name"].get<std::string>();
        if (!seen_names.insert(meta.name).second) {
            error = "channel " + topic + " Schema 变量名重复: " + meta.name;
            return false;
        }
        // 可选展示字段：缺失/类型不符按空处理（不影响解码键序）
        if (variable.contains("description") &&
            variable["description"].is_string()) {
            meta.description = variable["description"].get<std::string>();
        }
        if (variable.contains("conversion") &&
            variable["conversion"].is_object()) {
            const auto& conversion = variable["conversion"];
            if (conversion.contains("unit") && conversion["unit"].is_string()) {
                meta.unit = conversion["unit"].get<std::string>();
            }
            if (conversion.contains("kind") &&
                conversion["kind"].is_string()) {
                meta.conversion_kind = conversion["kind"].get<std::string>();
            }
        }
        if (variable.contains("data_type") &&
            variable["data_type"].is_string()) {
            meta.data_type = variable["data_type"].get<std::string>();
        }
        // dimensions 非空 = 数组变量（设计 §4.2：空=标量）
        if (variable.contains("dimensions") &&
            variable["dimensions"].is_array() &&
            !variable["dimensions"].empty()) {
            meta.is_array = true;
        }
        variables.push_back(std::move(meta));
    }
    return true;
}

/**
 * @brief 把 ASCII 文本转为小写，供类型标识大小写不敏感比较。
 * @param text 待归一化文本（可为空）。
 * @return 转换为小写的副本；非 ASCII 字节原样保留（不依赖 locale）。
 */
std::string ToAsciiLower(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    return result;
}

/**
 * @brief 按变量元数据推断 JSON Schema 的单一元素类型（Foxglove 兼容）。
 * @param meta 录制 Schema 中提取的变量元数据。
 * @return 单一字符串类型：is_array → "array"；data_type 或
 *         conversion.kind 为 tabverb（大小写不敏感）→ "string"；
 *         data_type 为 boolean（大小写不敏感）→ "boolean"；其余含缺失/
 *         未知/数值类型 → "number"。
 * @details 不推断 integer（Foxglove integer 映射为 32 位整数，会截断
 *          64 位物理值与 JS 2^53 精度约定冲突）；不声明 null，invalid
 *          样本在运行时仍输出 null（Foxglove 容忍）。数组先于元素类型
 *          判断，元素类型由调用方对同一份元数据去掉数组标记后递归推断。
 */
[[nodiscard]] std::string InferJsonType(const VariableSchemaMeta& meta) {
    if (meta.is_array) {
        return "array";
    }
    if (ToAsciiLower(meta.conversion_kind) == "tabverb") {
        return "string";
    }
    const std::string data_type = ToAsciiLower(meta.data_type);
    if (data_type == "string") {
        return "string";
    }
    if (data_type == "boolean") {
        return "boolean";
    }
    return "number";
}

/**
 * @brief 按设计 §6.2 第 4 条构建输出 JSON Schema 文档。
 * @param variables 输入 Schema 变量元数据（顺序即 required 顺序）。
 * @return JSON Schema：type=object，properties 每变量一个单一字符串 type
 *         （number/boolean/string/array，见 InferJsonType），title=规范名，
 *         description="<描述> [单位]"，数组变量附 items.type（按元素元数据
 *         推断的单一类型），required=全部变量名（invalid 输出 null 而 schema
 *         不声明 null；键恒存在）。
 */
nlohmann::json BuildOutputSchema(
    const std::vector<VariableSchemaMeta>& variables) {
    nlohmann::json properties = nlohmann::json::object();
    nlohmann::json required = nlohmann::json::array();
    for (const VariableSchemaMeta& variable : variables) {
        // 单个字符串 type 是 Foxglove jsonschema→datatype 的必需形态
        const std::string json_type = InferJsonType(variable);
        nlohmann::json property;
        property["type"] = json_type;
        property["title"] = variable.name;
        // description 拼接 "<description> [unit]"（空部分省略）
        std::string description = variable.description;
        if (!variable.unit.empty()) {
            description += description.empty()
                               ? "[" + variable.unit + "]"
                               : " [" + variable.unit + "]";
        }
        property["description"] = description;
        if (json_type == "array") {
            // 数组变量：items 按去掉数组标记后的元素元数据推断单一类型
            VariableSchemaMeta element = variable;
            element.is_array = false;
            nlohmann::json items;
            items["type"] = InferJsonType(element);
            property["items"] = items;
        }
        properties[variable.name] = property;
        required.push_back(variable.name);
    }
    nlohmann::json schema;
    schema["type"] = "object";
    schema["properties"] = properties;
    schema["required"] = required;
    return schema;
}

/**
 * @brief 物理值 → JSON 标量。
 * @param value 五选一变体物理值。
 * @return int64/uint64/double → number，bool → true/false，
 *         string → 字符串（nlohmann 按变体备选类型自动选择 JSON 类型）。
 */
nlohmann::json PhysicalValueToJson(const MeasurementValue& value) {
    return std::visit(
        [](const auto& v) -> nlohmann::json { return nlohmann::json(v); },
        value);
}

/**
 * @brief 单样本 → JSON 值（设计 §6.2 第 5 条）。
 * @param sample 解码出的测量样本。
 * @return invalid → null（不输出陈旧值，Plot 曲线正确断点）；
 *         数组 → JSON 数组（逐元素同标量规则）；标量 → 物理值。
 * @details 不输出 raw/error（精简决策，原始字节仍在录制原件中）。
 */
nlohmann::json SampleToJson(const MeasurementSample& sample) {
    if (!sample.valid) {
        return nlohmann::json();  // 默认构造即 JSON null
    }
    if (sample.is_array) {
        nlohmann::json array = nlohmann::json::array();
        for (const MeasurementValue& element : sample.elements) {
            array.push_back(PhysicalValueToJson(element));
        }
        return array;
    }
    return PhysicalValueToJson(sample.value);
}

/**
 * @brief 把输入 Metadata/Attachment 原样复制到输出（设计 §6.2 第 6 条）。
 * @param reader 已 readSummary 的输入 reader（索引提供记录偏移）。
 * @param writer 已 open 的输出 writer。
 * @param metadata_count 输出参数：成功复制的 Metadata 条数。
 * @param attachment_count 输出参数：成功复制的 Attachment 条数。
 * @param error 失败时填中文原因（调用方负责 terminate）。
 * @return 全部记录复制成功返回 true。
 * @details Metadata/Attachment 位于 Data 段 Chunk 之外，按索引偏移用
 *          ReadRecord+Parse* 回读；Attachment.data 指向 reader 内部
 *          缓冲（下一次 read 即失效），必须先拷贝字节再写出。 CRC 由
 *          输出 writer 按自身选项重算，数据字节与时间戳/名称不变。
 */
bool CopyProvenanceRecords(mcap::McapReader& reader, mcap::McapWriter& writer,
                           std::uint64_t& metadata_count,
                           std::uint64_t& attachment_count,
                           std::string& error) {
    mcap::IReadable* source = reader.dataSource();
    if (source == nullptr) {
        error = "输入 MCAP 未打开，无法复制 Metadata/Attachment";
        return false;
    }
    // ---- Metadata：name + 键值 map 原样复制 ----
    for (const auto& [name, index] : reader.metadataIndexes()) {
        mcap::Record record{};
        if (const auto status =
                mcap::McapReader::ReadRecord(*source, index.offset, &record);
            !status.ok()) {
            error = "读取 Metadata 记录失败 (" + name + "): " + status.message;
            return false;
        }
        if (record.opcode != mcap::OpCode::Metadata) {
            error = "Metadata 索引偏移处记录类型不符 (" + name + ")";
            return false;
        }
        mcap::Metadata metadata;
        if (const auto status =
                mcap::McapReader::ParseMetadata(record, &metadata);
            !status.ok()) {
            error = "解析 Metadata 记录失败 (" + name + "): " + status.message;
            return false;
        }
        if (const auto status = writer.write(metadata); !status.ok()) {
            error = "写入输出 Metadata 失败 (" + name + "): " + status.message;
            return false;
        }
        ++metadata_count;
    }
    // ---- Attachment：A2L 快照字节原样复制 ----
    for (const auto& [name, index] : reader.attachmentIndexes()) {
        mcap::Record record{};
        if (const auto status =
                mcap::McapReader::ReadRecord(*source, index.offset, &record);
            !status.ok()) {
            error = "读取 Attachment 记录失败 (" + name +
                    "): " + status.message;
            return false;
        }
        if (record.opcode != mcap::OpCode::Attachment) {
            error = "Attachment 索引偏移处记录类型不符 (" + name + ")";
            return false;
        }
        mcap::Attachment attachment;
        if (const auto status =
                mcap::McapReader::ParseAttachment(record, &attachment);
            !status.ok()) {
            error = "解析 Attachment 记录失败 (" + name +
                    "): " + status.message;
            return false;
        }
        // reader 缓冲在下一次 read 时失效：先拷贝到本地再写出
        std::vector<std::byte> data_copy;
        if (attachment.dataSize != 0U) {
            data_copy.assign(attachment.data,
                             attachment.data + attachment.dataSize);
        }
        attachment.data = data_copy.data();
        if (const auto status = writer.write(attachment); !status.ok()) {
            error = "写入输出 Attachment 失败 (" + name +
                    "): " + status.message;
            return false;
        }
        ++attachment_count;
    }
    return true;
}

}  // namespace

[[nodiscard]] bool ConvertXcpMcapToJson(const std::string& input_path,
                                      const std::string& output_path,
                                      std::string& error) {
    error.clear();
    mcap::McapWriter writer;
    bool writer_opened = false;
    // 统一失败出口：输出已打开则 terminate 截断（不写 footer/summary，
    // 不产出可被 Foxglove 识别的半截文件），并填中文 error
    const auto fail = [&](const std::string& reason) {
        if (writer_opened) {
            writer.terminate();
            writer_opened = false;
        }
        error = reason;
        return false;
    };
    try {
        // ---- 规则 1：输出已存在 → 拒绝（fail-closed，不覆盖）----
        std::error_code ec;
        if (std::filesystem::exists(output_path, ec)) {
            return fail("输出文件已存在，拒绝覆盖: " + output_path);
        }
        if (ec) {
            return fail("无法检查输出路径: " + output_path + " (" +
                        ec.message() + ")");
        }
        // ---- 规则 1：打开输入并校验 magic/Header ----
        mcap::McapReader reader;
        if (const auto status = reader.open(input_path); !status.ok()) {
            return fail("无法打开输入 MCAP: " + input_path + " (" +
                        status.message + ")");
        }
        // Summary 缺失/损坏时回退全文件扫描（仍失败则报错退出）
        if (const auto status =
                reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan);
            !status.ok()) {
            return fail("输入 MCAP 摘要读取失败: " + status.message);
        }
        // ---- 规则 2：筛选 xcp channel（无任何 xcp channel → 报错）----
        std::vector<mcap::ChannelPtr> xcp_channels;
        for (const auto& [id, channel] : reader.channels()) {
            if (channel && channel->messageEncoding == kXcpDaqFrameEncoding) {
                xcp_channels.push_back(channel);
            }
        }
        if (xcp_channels.empty()) {
            return fail("输入 MCAP 无 xcp-daq-frame channel，无可转换内容: " +
                        input_path);
        }
        // 按输入 channel id 排序，保证输出注册顺序确定（可复现）
        std::sort(xcp_channels.begin(), xcp_channels.end(),
                  [](const mcap::ChannelPtr& a, const mcap::ChannelPtr& b) {
                      return a->id < b->id;
                  });
        // 逐 channel 解析 Schema 变量顺序（在打开输出之前完成，
        // Schema 非法时不产生输出文件）
        std::vector<XcpChannelPlan> plans;
        plans.reserve(xcp_channels.size());
        for (const mcap::ChannelPtr& channel : xcp_channels) {
            XcpChannelPlan plan;
            plan.input = channel;
            std::string reason;
            if (!ParseInputSchema(reader.schema(channel->schemaId),
                                  channel->topic, plan.variables, reason)) {
                return fail(reason);
            }
            plan.names.reserve(plan.variables.size());
            for (const VariableSchemaMeta& variable : plan.variables) {
                plan.names.push_back(variable.name);
            }
            plans.push_back(std::move(plan));
        }
        // ---- 规则 3：打开输出 writer（profile=xcp、不压缩、默认
        //      1MiB chunk + 完整 summary/index）----
        mcap::McapWriterOptions options{kMcapProfile};
        // 显式不压缩（McapWriterOptions 默认 Zstd；两 NO_* 宏下实现
        // 也会回退不压缩，显式声明与设计一致）
        options.compression = mcap::Compression::None;
        if (const auto status = writer.open(output_path, options);
            !status.ok()) {
            return fail("无法创建输出 MCAP: " + output_path + " (" +
                        status.message + ")");
        }
        writer_opened = true;
        // ---- 规则 3/4：为每个 xcp channel 注册输出 Schema/Channel ----
        std::unordered_map<mcap::ChannelId, std::size_t> plan_by_channel;
        for (std::size_t i = 0; i < plans.size(); ++i) {
            XcpChannelPlan& plan = plans[i];
            const std::string schema_text =
                BuildOutputSchema(plan.variables).dump();
            // Schema 名用 topic（自描述）；encoding=jsonschema
            mcap::Schema out_schema{plan.input->topic, kJsonSchemaEncoding,
                                    schema_text};
            writer.addSchema(out_schema);
            plan.output_schema_id = out_schema.id;
            // topic 不变、messageEncoding=json、metadata 原样复制
            mcap::Channel out_channel{plan.input->topic, kJsonEncoding,
                                      out_schema.id, plan.input->metadata};
            writer.addChannel(out_channel);
            plan.output_channel_id = out_channel.id;
            plan_by_channel.emplace(plan.input->id, i);
        }
        // ---- 规则 6：Metadata/Attachment 原样复制（保留溯源）----
        std::uint64_t metadata_count = 0;
        std::uint64_t attachment_count = 0;
        std::string reason;
        if (!CopyProvenanceRecords(reader, writer, metadata_count,
                                   attachment_count, reason)) {
            return fail(reason);
        }
        // ---- 规则 5：逐消息解码 → 扁平 JSON 物理值 ----
        mcap::ReadMessageOptions read_options;  // 默认 FileOrder、全时间范围
        std::optional<mcap::Status> first_problem;
        const auto on_problem = [&](const mcap::Status& status) {
            if (!first_problem.has_value()) {
                first_problem = status;
            }
        };
        auto view = reader.readMessages(on_problem, read_options);
        std::uint64_t message_count = 0;
        for (const mcap::MessageView& message_view : view) {
            const mcap::Message& message = message_view.message;
            const auto it = plan_by_channel.find(message.channelId);
            if (it == plan_by_channel.end()) {
                continue;  // 非 xcp channel：不转换（输出仅物理值 JSON）
            }
            XcpChannelPlan& plan = plans[it->second];
            ++plan.message_count;
            MeasurementFrame frame;
            std::string decode_error;
            if (!DecodeXcpDaqFrame(
                    message.data, static_cast<std::size_t>(message.dataSize),
                    plan.names, frame, decode_error)) {
                return fail("channel " + plan.input->topic + " 消息 " +
                            std::to_string(plan.message_count) + " " +
                            decode_error);
            }
            // 扁平 JSON 对象 {变量名: 物理值}；样本名由解码器按
            // Schema 变量顺序填充，键序与 required 一致
            nlohmann::json doc = nlohmann::json::object();
            for (const MeasurementSample& sample : frame.samples) {
                doc[sample.name] = SampleToJson(sample);
            }
            // ECU 字符串可能含非 UTF-8 字节：非法序列替换为 U+FFFD，
            // 保证输出恒为合法 JSON（Foxglove 可解析）
            const std::string payload = doc.dump(
                -1, ' ', false, nlohmann::json::error_handler_t::replace);
            mcap::Message out_message;
            out_message.channelId = plan.output_channel_id;
            // 时间轴与录制一致：logTime/publishTime/sequence 原样保留
            out_message.sequence = message.sequence;
            out_message.logTime = message.logTime;
            out_message.publishTime = message.publishTime;
            out_message.data =
                reinterpret_cast<const std::byte*>(payload.data());
            out_message.dataSize = payload.size();
            if (const auto status = writer.write(out_message); !status.ok()) {
                return fail("写入输出消息失败 (channel " + plan.input->topic +
                            "): " + status.message);
            }
            ++message_count;
        }
        // 坏记录会中止迭代：必须检查视图状态与回调问题，不能视为成功
        if (const auto& status = view.status(); !status.ok()) {
            return fail("读取输入消息失败: " + status.message);
        }
        if (first_problem.has_value() && !first_problem->ok()) {
            return fail("读取输入消息失败: " + first_problem->message);
        }
        // ---- 规则 7：close 写 summary/footer ----
        writer.close();
        writer_opened = false;
        std::cerr << "xcp_mcap_export: 转换完成 " << output_path << " (channel "
                  << plans.size() << ", 消息 " << message_count
                  << ", metadata " << metadata_count << ", attachment "
                  << attachment_count << ")\n";
        return true;
    } catch (const nlohmann::json::exception& e) {
        return fail(std::string("JSON 处理失败: ") + e.what());
    } catch (const std::exception& e) {
        // 含 FileWriter 写盘失败抛出的 std::system_error
        return fail(std::string("转换异常: ") + e.what());
    } catch (...) {
        return fail("转换异常: 未知错误");
    }
}

}  // namespace calmcar::xcp::tools
