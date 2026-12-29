/**
 * @file mcap_recorder.cpp
 * @brief DAQ 事件通道 MCAP 异步录制器实现（设计 §3.3/§4.1/§4.2）。
 *
 * 本 TU 是 xcp_master 目标内唯一的 MCAP_IMPLEMENTATION TU：
 * 序列化调用 xcp_daq_frame_codec.hpp 的 EncodeXcpDaqFrame（xcp-daq-frame/1），
 * 经 mcap::McapWriter 落盘（profile="xcp"、不压缩、默认 1MiB chunk、
 * 完整 summary/index/CRC）。
 *
 * 线程与所有权：
 * - mcap 写入器由「Open（命令线程，线程启动前）→ 录制线程 → Stop（join 后）」
 *   串行独占，无需对写入器加锁。
 * - 队列/运行标志/统计由 mutex_ 保护；Push 仅做入队，不做磁盘 I/O。
 * - 通道注册表 channels_ 仅录制线程访问（DAQ 运行期 ODT 布局不可变，
 *   首帧 samples 顺序即 Schema 变量键序）。
 *
 * 设计：code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md §3.3/§4。
 */

#include "mcap_recorder.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "xcp_daq_frame_codec.hpp"

// MCAP 实现宏：上游要求整个可执行文件恰好一个实现 TU（writer.inl/reader.inl
// 的函数定义非 inline，见 mcap cpp/README.md）。xcp_master 目标内由本 TU 提供。
// 当本文件与另一个 mcap 实现 TU（tools/mcap_export/mcap_json_convert.cpp）被
// 链接进同一可执行文件（XcpMcapExportTest）时，构建系统对本源文件定义
// XCP_MCAP_RECORDER_NO_MCAP_IMPL 关闭此处实现，避免重复符号链接错误。
#ifndef XCP_MCAP_RECORDER_NO_MCAP_IMPL
#define MCAP_IMPLEMENTATION
#endif
#include <mcap/mcap.hpp>

namespace calmcar::xcp::tools {

namespace {

/// @brief 队列元素：测量帧深拷贝 + Push
/// 时刻系统时钟纳秒（logTime/publishTime）。
struct QueuedFrame {
    MeasurementFrame frame;  ///< 帧深拷贝（含 raw 字节）
    mcap::Timestamp log_time_ns =
        0;  ///< Push 时刻墙钟纳秒（XCP 单调时间戳在消息体内）
};

/// @brief 每个 (daq_list, odt) 的通道状态（仅录制线程访问）。
struct ChannelState {
    mcap::ChannelId channel_id = 0;  ///< mcap 生成的 channel id
    std::uint32_t next_sequence =
        0;  ///< 本 channel 下一条消息的 sequence（递增）
};

/// @brief Schema JSON 的 layout 字段：§4.3
/// 二进制布局的字段级描述（自描述、可离线解码）。
constexpr const char* kFrameLayoutDescription =
    "xcp-daq-frame/1 小端二进制布局。帧头: u16 daq_list, u8 odt, "
    "u8 frame_flags(bit0=timestamp_valid,bit1=counter_present), "
    "u64 timestamp_ns, u64 timestamp_raw, "
    "u8 timestamp_source(0=None,1=Dto,2=Reconstructed), "
    "u8 counter(仅 frame_flags.bit1 时存在), u8 counter_lost_before, "
    "u16 sample_index, u16 sample_count, u16 variable_count。"
    "每变量(顺序与 variables 一致): u8 sample_flags(bit0=valid,bit1=is_array,"
    "bit2=has_error), u16 raw_size + raw 字节(ECU 内存原始字节,invalid "
    "也保留); "
    "valid 时: is_array → u16 element_count + 逐元素 PhysicalValue, "
    "否则单个 PhysicalValue; has_error 时: u16 len + error UTF-8 字节。"
    "PhysicalValue: u8 tag(0=int64,1=uint64,2=double,3=bool,4=string) + 载荷"
    "(i64/u64/f64 各 8 字节小端,f64 为 IEEE754 位模式; bool 1 字节; "
    "string=u16 len+字节)。变量名不写入消息体,由本 Schema variables 顺序提供。";

/// @brief 当前系统时钟的 Unix 纳秒（C++20 起 system_clock 即 Unix
/// 时钟，跨平台）。
[[nodiscard]] mcap::Timestamp NowSystemNs() {
    return static_cast<mcap::Timestamp>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

/// @brief UTC ISO8601 秒级时间串（created_utc 元数据用，纯标准库、线程安全）。
[[nodiscard]] std::string UtcIso8601Now() {
    const auto now = std::chrono::system_clock::now();
    const auto secs = std::chrono::floor<std::chrono::seconds>(now);
    const auto days = std::chrono::floor<std::chrono::days>(secs);
    const std::chrono::year_month_day ymd{days};
    const std::chrono::hh_mm_ss<std::chrono::seconds> hms{secs - days};
    char buffer[32];
    std::snprintf(
        buffer, sizeof(buffer), "%04d-%02u-%02uT%02lld:%02lld:%02lldZ",
        static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
        static_cast<unsigned>(ymd.day()),
        static_cast<long long>(hms.hours().count()),
        static_cast<long long>(hms.minutes().count()),
        static_cast<long long>(hms.seconds().count()));
    return std::string(buffer);
}

/**
 * @brief 把 JSON 文本解析为对象嵌入 Schema/metadata。
 * @param text JSON 文本（ConversionInfo/MemorySegmentInfo/session 事实）。
 * @return 空文本→null；合法
 * JSON→解析后的值；解析失败→原样字符串（防御，不丢信息）。
 */
[[nodiscard]] nlohmann::json EmbedJsonText(const std::string& text) {
    if (text.empty()) {
        return nullptr;
    }
    // allow_exceptions=false：非法 JSON 返回 discarded，不抛异常
    nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        return text;
    }
    return parsed;
}

/// @brief 按设计 §4.2 把单个变量元数据转为 Schema JSON 对象。
[[nodiscard]] nlohmann::json VariableToJson(const RecordedVariableMeta& meta) {
    nlohmann::json j;
    j["name"] = meta.name;
    j["module"] = meta.module_name;
    j["description"] = meta.description;
    j["address"] = meta.address;
    j["address_extension"] = meta.address_extension;
    j["data_type"] = meta.data_type;
    j["element_size_bytes"] = meta.element_size_bytes;
    j["dimensions"] = meta.dimensions;
    j["byte_order"] = meta.byte_order;
    j["array_order"] = meta.array_order;
    j["bit_mask"] = meta.bit_mask;
    if (meta.daq_bit_offset.has_value()) {
        j["daq_bit_offset"] = *meta.daq_bit_offset;
    } else {
        j["daq_bit_offset"] = nullptr;
    }
    j["conversion"] = EmbedJsonText(meta.conversion_json);
    j["ref_memory_segment"] = meta.ref_memory_segment;
    j["memory_segment"] = EmbedJsonText(meta.memory_segment_json);
    j["have_limit"] = meta.have_limit;
    j["lower_limit"] = meta.lower_limit;
    j["upper_limit"] = meta.upper_limit;
    j["event_channel"] = meta.event_channel;
    return j;
}

}  // namespace

/**
 * @brief 录制器实现（pimpl）：mcap 写入器 + 有界队列 + 录制线程 + 统计。
 */
struct McapRecorder::Impl {
    /// @brief 构造：capacity 为队列容量（0 按 1 处理，避免空队列 pop_front）。
    explicit Impl(std::size_t capacity)
        : queue_capacity_(std::max<std::size_t>(1U, capacity)) {}

    // ---- 配置与描述（Open 写入，录制线程只读；线程启动建立
    // happens-before）----
    std::size_t queue_capacity_;  ///< 有界队列容量（帧数）
    RecorderDescription desc_;    ///< 录制描述深拷贝

    // ---- mcap 写入器：Open（线程启动前）→ 录制线程 → Stop（join 后）串行独占
    // ---- 每次 Open 新建实例：上游 close/terminate 后 schemas_/channels_
    // 残留， 复用同一实例会污染下一次录制的 summary，故按录制会话新建。
    std::unique_ptr<mcap::McapWriter> writer_;
    bool writer_opened_ =
        false;  ///< 写入器是否处于打开态（Stop 据此决定是否 close）

    // ---- 线程与队列（mutex_ 保护）----
    mutable std::mutex
        mutex_;  ///< 保护队列/运行标志/统计（Running 为 const 故 mutable）
    std::condition_variable cv_;     ///< 队列非空或停止时唤醒录制线程
    std::deque<QueuedFrame> queue_;  ///< 有界帧队列（满丢最旧）
    bool running_ = false;  ///< 录制运行中（接受 Push）；停止/错误置 false
    bool stop_requested_ = false;  ///< 正常停止请求（录制线程据此排空剩余帧）
    std::thread thread_;           ///< 录制线程

    // ---- 统计（mutex_ 保护）----
    std::uint64_t frames_written_ = 0;    ///< 成功写入帧数
    std::uint64_t frames_dropped_ = 0;    ///< 队满丢弃帧数
    std::uint64_t channels_created_ = 0;  ///< 惰性创建 channel 数
    std::string last_error_;              ///< 写盘错误文本（空=正常）

    // ---- 通道注册表（仅录制线程访问）----
    std::map<std::pair<std::uint16_t, std::uint8_t>, ChannelState> channels_;

    /// @brief 打开文件、写元数据/附件并启动录制线程（见 McapRecorder::Open）。
    bool Open(const std::string& path, const RecorderDescription& desc,
              std::string& error);
    /// @brief 非阻塞入队（见 McapRecorder::Push）。
    void Push(const MeasurementFrame& frame);
    /// @brief 停线程、排空、关闭文件并返回统计（见 McapRecorder::Stop）。
    RecorderStats Stop();
    /// @brief 运行标志的线程安全快照。
    [[nodiscard]] bool Running() const;
    /// @brief 录制线程主循环：取帧→惰性建 channel→编码→写盘。
    void RecordLoop();
    /// @brief 写一帧（含首帧惰性注册）；失败置错误并 terminate，返回 false。
    bool WriteFrame(const QueuedFrame& item);
    /// @brief 首帧惰性注册 Schema/Channel（设计 §4.1/§4.2）；失败填 error。
    bool RegisterChannel(const MeasurementFrame& frame, ChannelState& out,
                         std::string& error);
    /// @brief 错误收尾：置 last_error/running_=false 并 terminate 截断（不写
    /// footer）。
    void Fail(const std::string& error);
};

bool McapRecorder::Impl::Open(const std::string& path,
                              const RecorderDescription& desc,
                              std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) {
            error = "录制已在运行，拒绝重复 Open";
            return false;
        }
    }
    // 兜底回收上一次录制线程（正常流程 Stop 已 join；此处防漏调）
    if (thread_.joinable()) {
        thread_.join();
    }
    // fail-closed：目标文件已存在一律拒绝，不覆盖（设计 §3.3/§7）
    std::error_code ec;
    const bool file_exists = std::filesystem::exists(path, ec);
    if (ec) {
        error = "检查录制目标路径失败: " + ec.message();
        return false;
    }
    if (file_exists) {
        error = "录制目标文件已存在（不覆盖）: " + path;
        return false;
    }
    // 每次录制新建写入器实例，规避上游 close 后 schemas/channels 残留
    writer_ = std::make_unique<mcap::McapWriter>();
    // profile="xcp"、不压缩、数据段 CRC 开；其余默认（1MiB chunk、
    // summary/message index/chunk index/statistics/chunk CRC/attachment CRC
    // 全开）
    mcap::McapWriterOptions options{"xcp"};
    options.compression = mcap::Compression::None;
    options.enableDataCRC = true;
    const mcap::Status open_status = writer_->open(path, options);
    if (!open_status.ok()) {
        writer_.reset();
        error = "打开 MCAP 录制文件失败: " + open_status.message;
        return false;
    }
    writer_opened_ = true;
    // ---- Metadata(xcp_master.recording)：录制溯源 JSON（设计 §3.3）----
    // mcap Metadata 值只能是字符串，故整份 JSON 文档放在 "json" 键下。
    nlohmann::json recording;
    recording["tool"] = "xcp_master";
    recording["created_utc"] = UtcIso8601Now();
    recording["endpoint"] = desc.endpoint;
    recording["mode"] = "daq";
    recording["a2l_path"] = desc.a2l_path;
    recording["session"] = EmbedJsonText(desc.session_json);
    // watched：规范名列表（排序保证确定性输出）
    std::vector<std::string> watched;
    watched.reserve(desc.variables.size());
    for (const auto& entry : desc.variables) {
        watched.push_back(entry.first);
    }
    std::sort(watched.begin(), watched.end());
    recording["watched"] = watched;
    // A2L 读取失败（附件空）时在 metadata 注明（设计 §7）
    recording["a2l_attached"] = !desc.a2l_attachment.empty();
    mcap::Metadata metadata;
    metadata.name = "xcp_master.recording";
    metadata.metadata["json"] = recording.dump();
    const mcap::Status meta_status = writer_->write(metadata);
    if (!meta_status.ok()) {
        writer_->terminate();
        writer_.reset();
        writer_opened_ = false;
        error = "写录制元数据失败: " + meta_status.message;
        return false;
    }
    // ---- Attachment：A2L 文件原始文本快照（仅当非空，设计 §3.3）----
    if (!desc.a2l_attachment.empty()) {
        mcap::Attachment attachment;
        attachment.logTime = NowSystemNs();
        attachment.createTime = attachment.logTime;
        std::string filename =
            std::filesystem::path(desc.a2l_path).filename().string();
        if (filename.empty()) {
            filename = "recording.a2l";
        }
        attachment.name = filename;
        attachment.mediaType = "text/plain";
        attachment.dataSize = desc.a2l_attachment.size();
        attachment.data =
            reinterpret_cast<const std::byte*>(desc.a2l_attachment.data());
        attachment.crc = 0;  // 由写入器按选项计算填充
        const mcap::Status att_status = writer_->write(attachment);
        if (!att_status.ok()) {
            writer_->terminate();
            writer_.reset();
            writer_opened_ = false;
            error = "写 A2L 附件失败: " + att_status.message;
            return false;
        }
    }
    // ---- 保存描述、清零统计、启动录制线程 ----
    desc_ = desc;
    channels_.clear();  // 录制线程尚未启动，安全
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frames_written_ = 0;
        frames_dropped_ = 0;
        channels_created_ = 0;
        last_error_.clear();
        queue_.clear();
        stop_requested_ = false;
        running_ = true;
    }
    thread_ = std::thread([this] { RecordLoop(); });
    return true;
}

void McapRecorder::Impl::Push(const MeasurementFrame& frame) {
    // logTime/publishTime = Push 时刻系统时钟纳秒（主机接收墙钟）
    const mcap::Timestamp now_ns = NowSystemNs();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return;  // 未运行/已停止：忽略（含 Stop 后迟到帧，无悬垂）
    }
    if (queue_.size() >= queue_capacity_) {
        queue_.pop_front();  // 有损队列：丢最旧帧
        ++frames_dropped_;
    }
    queue_.push_back(QueuedFrame{frame, now_ns});  // 深拷贝（含 raw）
    cv_.notify_one();
}

RecorderStats McapRecorder::Impl::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) {
            running_ = false;
            stop_requested_ = true;  // 正常停止：录制线程排空剩余帧后退出
        }
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    // 正常收尾写 summary/footer；错误路径已
    // terminate（writer_opened_=false），不再 close
    if (writer_opened_ && writer_) {
        writer_->close();
        writer_opened_ = false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    RecorderStats stats;
    stats.frames_written = frames_written_;
    stats.frames_dropped = frames_dropped_;
    stats.channels_created = channels_created_;
    stats.last_error = last_error_;
    return stats;
}

bool McapRecorder::Impl::Running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

void McapRecorder::Impl::RecordLoop() {
    for (;;) {
        QueuedFrame item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !running_; });
            if (queue_.empty()) {
                break;  // 已停止且排空 → 退出
            }
            if (!running_ && !stop_requested_) {
                break;  // 错误停止 → 不排空，立即退出（文件已 terminate 截断）
            }
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        if (!WriteFrame(item)) {
            break;  // 失败已在 WriteFrame 内置错误并 terminate
        }
    }
}

bool McapRecorder::Impl::WriteFrame(const QueuedFrame& item) {
    const MeasurementFrame& frame = item.frame;
    // 按 (daq_list, odt) 查 channel；首帧惰性注册（设计 §3.3/§4.1）
    const auto key = std::make_pair(frame.daq_list, frame.odt);
    auto it = channels_.find(key);
    if (it == channels_.end()) {
        ChannelState state;
        std::string error;
        if (!RegisterChannel(frame, state, error)) {
            Fail(error);
            return false;
        }
        it = channels_.emplace(key, state).first;
        std::lock_guard<std::mutex> lock(mutex_);
        ++channels_created_;
    }
    ChannelState& state = it->second;
    // 序列化为 xcp-daq-frame/1 消息体（raw + 物理值，§4.3 布局）
    const std::vector<std::byte> bytes = EncodeXcpDaqFrame(frame);
    mcap::Message message;
    message.channelId = state.channel_id;
    message.sequence = state.next_sequence;  // 每 channel 独立递增
    message.logTime = item.log_time_ns;
    message.publishTime = item.log_time_ns;
    message.dataSize = bytes.size();
    message.data = bytes.data();
    const mcap::Status status = writer_->write(message);
    if (!status.ok()) {
        Fail("写 MCAP 消息失败: " + status.message);
        return false;
    }
    ++state.next_sequence;
    std::lock_guard<std::mutex> lock(mutex_);
    ++frames_written_;
    return true;
}

bool McapRecorder::Impl::RegisterChannel(const MeasurementFrame& frame,
                                         ChannelState& out,
                                         std::string& error) {
    // 变量顺序 = 首帧 samples 顺序（=ODT entry 顺序，DAQ 运行期布局不可变）；
    // 元数据来自 RecorderDescription.variables 映射（设计 §4.2）。
    nlohmann::json variables = nlohmann::json::array();
    std::uint16_t event_channel = 0;
    bool have_event = false;
    for (const MeasurementSample& sample : frame.samples) {
        const auto found = desc_.variables.find(sample.name);
        if (found == desc_.variables.end()) {
            // fail-closed：元数据缺失无法生成完整 Schema，停止录制并报错
            error =
                "变量元数据缺失（RecorderDescription.variables 无此规范名）: " +
                sample.name;
            return false;
        }
        const RecordedVariableMeta& meta = found->second;
        variables.push_back(VariableToJson(meta));
        if (!have_event) {
            event_channel = meta.event_channel;
            have_event = true;
        }
    }
    // ---- Schema（每 channel 一个，encoding=json，设计 §4.2）----
    nlohmann::json schema_json;
    schema_json["encoding"] = "xcp-daq-frame/1";
    schema_json["layout"] = kFrameLayoutDescription;
    schema_json["variables"] = variables;
    const std::string schema_text = schema_json.dump();
    // topic：event/<通道号>/daq/<daq_list>/odt/<odt>（设计 §4.1）
    const std::string topic = "event/" + std::to_string(event_channel) +
                              "/daq/" + std::to_string(frame.daq_list) +
                              "/odt/" + std::to_string(frame.odt);
    mcap::Schema schema;
    schema.name = topic;
    schema.encoding = "json";
    schema.data.assign(reinterpret_cast<const std::byte*>(schema_text.data()),
                       reinterpret_cast<const std::byte*>(schema_text.data() +
                                                          schema_text.size()));
    writer_->addSchema(schema);
    // ---- Channel（messageEncoding=xcp-daq-frame，设计 §4.1）----
    mcap::Channel channel;
    channel.topic = topic;
    channel.messageEncoding = "xcp-daq-frame";
    channel.schemaId = schema.id;
    // 事件归组信息（设计 §4.1）：event_channel/daq_list/odt 恒写；
    // RecorderDescription.events 提供事件元数据时补齐 event_name/
    // event_short_name/event_type/time_cycle/time_unit/max_daq_list（原始码）。
    channel.metadata["event_channel"] = std::to_string(event_channel);
    channel.metadata["daq_list"] = std::to_string(frame.daq_list);
    channel.metadata["odt"] = std::to_string(frame.odt);
    const auto event_found = desc_.events.find(event_channel);
    if (event_found != desc_.events.end()) {
        const RecordedEventMeta& event_meta = event_found->second;
        channel.metadata["event_name"] = event_meta.name;
        channel.metadata["event_short_name"] = event_meta.short_name;
        channel.metadata["event_type"] =
            std::to_string(static_cast<unsigned>(event_meta.type));
        channel.metadata["time_cycle"] =
            std::to_string(static_cast<unsigned>(event_meta.time_cycle));
        channel.metadata["time_unit"] =
            std::to_string(static_cast<unsigned>(event_meta.time_unit));
        channel.metadata["max_daq_list"] =
            std::to_string(static_cast<unsigned>(event_meta.max_daq_list));
    }
    writer_->addChannel(channel);
    out.channel_id = channel.id;
    out.next_sequence = 0;
    return true;
}

void McapRecorder::Impl::Fail(const std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = error;
        running_ = false;  // 停止接收 Push
    }
    // 错误路径：terminate 截断文件，不写 footer（设计 §3.3/§7）
    writer_->terminate();
    writer_opened_ = false;
}

// ---- McapRecorder 公开接口转发（pimpl）----

McapRecorder::McapRecorder(std::size_t queue_capacity)
    : impl_(std::make_unique<Impl>(queue_capacity)) {}

McapRecorder::~McapRecorder() {
    Stop();  // 析构兜底收尾
}

bool McapRecorder::Open(const std::string& path,
                        const RecorderDescription& desc, std::string& error) {
    return impl_->Open(path, desc, error);
}

void McapRecorder::Push(const calmcar::xcp::MeasurementFrame& frame) {
    impl_->Push(frame);
}

RecorderStats McapRecorder::Stop() { return impl_->Stop(); }

bool McapRecorder::Running() const { return impl_->Running(); }

}  // namespace calmcar::xcp::tools
