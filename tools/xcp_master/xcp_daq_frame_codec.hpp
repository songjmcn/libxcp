/**
 * @file xcp_daq_frame_codec.hpp
 * @brief DAQ 测量帧二进制编解码器（xcp-daq-frame/1，header-only）。
 *
 * 实现设计文档 §4.3 的消息体布局 v1（全部小端）：
 * @code
 * 帧头：
 *   u16 daq_list | u8 odt | u8 frame_flags
 *   u64 timestamp_ns | u64 timestamp_raw | u8 timestamp_source
 *   u8 counter（仅 frame_flags.bit1）| u8 counter_lost_before
 *   u16 sample_index | u16 sample_count | u16 variable_count
 * 每变量（顺序与 Schema variables 一致）：
 *   u8 sample_flags | u16 raw_size + raw 字节
 *   valid 时：is_array → u16 element_count + 逐元素 PhysicalValue；
 *             否则单个 PhysicalValue
 *   has_error 时：u16 len + error UTF-8 字节
 * PhysicalValue：u8 tag（0=i64 1=u64 2=f64 3=bool 4=string）+ 载荷
 *   （i64/u64/f64 各 8 字节；bool 1 字节；string = u16 len + 字节）
 * @endcode
 *
 * 录制器（mcap_recorder）、转换工具（xcp_mcap_export）与单元测试共用；
 * 仅依赖 libxcp/measurement/measurement_sample.hpp 与标准库，不依赖
 * MCAP/A2L。解码 fail-closed：任何长度不足、非法 tag、计数不符、未知
 * 标志位或尾部多余字节都返回 false 并填中文 error，绝不越界读。
 *
 * 变量名与逐样本时间戳不写入消息体：名字解码时由 Schema 变量顺序提供；
 * 样本时间戳按生产端约定恒等于帧时间戳（src/measurement/
 * measurement_session.cpp 中 sample.timestamp = frame_out.timestamp），
 * 解码时以帧时间戳恢复，保证会话产帧往返无损。
 */

#ifndef LIBXCP_TOOLS_XCP_MASTER_XCP_DAQ_FRAME_CODEC_HPP_
#define LIBXCP_TOOLS_XCP_MASTER_XCP_DAQ_FRAME_CODEC_HPP_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "libxcp/measurement/measurement_sample.hpp"

namespace calmcar::xcp::tools {

/// @brief xcp-daq-frame/1 编解码内部实现（布局常量与字节读写工具）。
namespace daq_frame_detail {

/// @brief frame_flags bit0：时间戳有效（timestamp_valid）。
inline constexpr std::uint8_t kFrameFlagTimestampValid = 0x01U;
/// @brief frame_flags bit1：DTO 计数器存在（counter 有值）。
inline constexpr std::uint8_t kFrameFlagCounterPresent = 0x02U;
/// @brief sample_flags bit0：样本有效（valid）。
inline constexpr std::uint8_t kSampleFlagValid = 0x01U;
/// @brief sample_flags bit1：数组样本（is_array）。
inline constexpr std::uint8_t kSampleFlagIsArray = 0x02U;
/// @brief sample_flags bit2：附带错误文本（error 非空）。
inline constexpr std::uint8_t kSampleFlagHasError = 0x04U;

/// @brief PhysicalValue 类型 tag：int64（载荷 8 字节小端）。
inline constexpr std::uint8_t kPhysicalTagInt64 = 0U;
/// @brief PhysicalValue 类型 tag：uint64（载荷 8 字节小端）。
inline constexpr std::uint8_t kPhysicalTagUint64 = 1U;
/// @brief PhysicalValue 类型 tag：double（IEEE754 位模式 8 字节小端）。
inline constexpr std::uint8_t kPhysicalTagDouble = 2U;
/// @brief PhysicalValue 类型 tag：bool（载荷 1 字节，0/1）。
inline constexpr std::uint8_t kPhysicalTagBool = 3U;
/// @brief PhysicalValue 类型 tag：string（u16 长度 + UTF-8 字节）。
inline constexpr std::uint8_t kPhysicalTagString = 4U;

/// @brief 向编码缓冲区追加 1 字节。
inline void AppendU8(std::vector<std::byte>& out, std::uint8_t value) {
    out.push_back(static_cast<std::byte>(value));
}

/// @brief 向编码缓冲区追加小端 16 位无符号整数。
inline void AppendU16(std::vector<std::byte>& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>(value & 0xFFU));
    out.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
}

/// @brief 向编码缓冲区追加小端 64 位无符号整数。
inline void AppendU64(std::vector<std::byte>& out, std::uint64_t value) {
    for (unsigned shift = 0U; shift < 64U; shift += 8U) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

/// @brief 向编码缓冲区追加原始字节块（ECU raw / UTF-8 文本）。
inline void AppendBytes(std::vector<std::byte>& out, const void* data,
                        std::size_t size) {
    if (size == 0U) return;  // 空块不追加，避免对空指针做算术
    const auto* bytes = static_cast<const std::byte*>(data);
    out.insert(out.end(), bytes, bytes + size);
}

/// @brief 按 §4.3 序列化一个物理值：u8 tag + 载荷。
/// @details tag 顺序由设计固定：0=i64、1=u64、2=f64、3=bool、4=string
///          （注意 bool/string 与 MeasurementValue 变体备选序号互换）。
inline void AppendPhysicalValue(std::vector<std::byte>& out,
                                const MeasurementValue& value) {
    std::visit(
        [&out](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::int64_t>) {
                AppendU8(out, kPhysicalTagInt64);
                AppendU64(out, static_cast<std::uint64_t>(v));
            } else if constexpr (std::is_same_v<T, std::uint64_t>) {
                AppendU8(out, kPhysicalTagUint64);
                AppendU64(out, v);
            } else if constexpr (std::is_same_v<T, double>) {
                // double 按 IEEE754 位模式搬运（三大平台均为 8 字节）
                static_assert(sizeof(double) == sizeof(std::uint64_t));
                std::uint64_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                AppendU8(out, kPhysicalTagDouble);
                AppendU64(out, bits);
            } else if constexpr (std::is_same_v<T, bool>) {
                AppendU8(out, kPhysicalTagBool);
                AppendU8(out, v ? 1U : 0U);
            } else if constexpr (std::is_same_v<T, std::string>) {
                AppendU8(out, kPhysicalTagString);
                // u16 长度上限 65535：ECU 字符串测量不可能超过
                AppendU16(out, static_cast<std::uint16_t>(v.size()));
                AppendBytes(out, v.data(), v.size());
            }
        },
        value);
}

/// @brief 带边界检查的小端字节读取器（解码专用，绝不越界读）。
class ByteReader {
public:
    /// @brief 构造：data 为消息体起点，size 为消息体字节数。
    ByteReader(const std::byte* data, std::size_t size)
        : data_(data), size_(size) {}

    /// @brief 剩余未读字节数。
    [[nodiscard]] std::size_t Remaining() const { return size_ - pos_; }

    /// @brief 读取 u8；长度不足返回 false（不修改 out）。
    bool ReadU8(std::uint8_t& out) {
        if (Remaining() < 1U) return false;
        out = static_cast<std::uint8_t>(data_[pos_]);
        pos_ += 1U;
        return true;
    }

    /// @brief 读取小端 u16；长度不足返回 false。
    bool ReadU16(std::uint16_t& out) {
        std::uint8_t lo = 0;
        std::uint8_t hi = 0;
        if (!ReadU8(lo) || !ReadU8(hi)) return false;
        out = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(lo) |
            (static_cast<std::uint16_t>(hi) << 8U));
        return true;
    }

    /// @brief 读取小端 u64；长度不足返回 false。
    bool ReadU64(std::uint64_t& out) {
        std::uint64_t value = 0;
        for (unsigned shift = 0U; shift < 64U; shift += 8U) {
            std::uint8_t byte = 0;
            if (!ReadU8(byte)) return false;
            value |= static_cast<std::uint64_t>(byte) << shift;
        }
        out = value;
        return true;
    }

    /// @brief 读取 n 字节原始块（零拷贝视图）；长度不足返回 false。
    bool ReadBytes(std::size_t n, const std::byte*& out) {
        if (Remaining() < n) return false;
        out = data_ + pos_;
        pos_ += n;
        return true;
    }

private:
    const std::byte* data_;  ///< 消息体起点
    std::size_t size_;       ///< 消息体总字节数
    std::size_t pos_ = 0;    ///< 当前读取偏移
};

/// @brief 读取一个 PhysicalValue；非法 tag/长度不足返回 false。
/// @param reader 字节读取器（失败时偏移可能部分前进，调用方须整体放弃）。
/// @param out 解码出的物理值（仅成功时有效）。
/// @param error 失败时填中文错误片段（不含统一前缀，由调用方补上下文）。
inline bool ReadPhysicalValue(ByteReader& reader, MeasurementValue& out,
                              std::string& error) {
    std::uint8_t tag = 0;
    if (!reader.ReadU8(tag)) {
        error = "物理值 tag 截断";
        return false;
    }
    switch (tag) {
        case kPhysicalTagInt64: {
            std::uint64_t bits = 0;
            if (!reader.ReadU64(bits)) {
                error = "int64 物理值载荷截断";
                return false;
            }
            out = static_cast<std::int64_t>(bits);
            return true;
        }
        case kPhysicalTagUint64: {
            std::uint64_t bits = 0;
            if (!reader.ReadU64(bits)) {
                error = "uint64 物理值载荷截断";
                return false;
            }
            out = bits;
            return true;
        }
        case kPhysicalTagDouble: {
            std::uint64_t bits = 0;
            if (!reader.ReadU64(bits)) {
                error = "double 物理值载荷截断";
                return false;
            }
            static_assert(sizeof(double) == sizeof(std::uint64_t));
            double value = 0.0;
            std::memcpy(&value, &bits, sizeof(value));
            out = value;
            return true;
        }
        case kPhysicalTagBool: {
            std::uint8_t byte = 0;
            if (!reader.ReadU8(byte)) {
                error = "bool 物理值载荷截断";
                return false;
            }
            out = (byte != 0U);
            return true;
        }
        case kPhysicalTagString: {
            std::uint16_t len = 0;
            if (!reader.ReadU16(len)) {
                error = "string 物理值长度截断";
                return false;
            }
            const std::byte* bytes = nullptr;
            if (!reader.ReadBytes(len, bytes)) {
                error = "string 物理值内容截断";
                return false;
            }
            out = std::string(reinterpret_cast<const char*>(bytes), len);
            return true;
        }
        default:
            error = "非法物理值 tag: " +
                    std::to_string(static_cast<unsigned>(tag));
            return false;
    }
}

}  // namespace daq_frame_detail

/**
 * @brief 把测量帧序列化为 xcp-daq-frame/1 消息体（小端，§4.3 布局 v1）。
 * @param frame 待编码测量帧；samples 顺序即 Schema 变量顺序。
 * @return 编码后的字节序列（帧头 + 逐变量段）。
 * @details frame_flags：bit0=timestamp_valid，bit1=counter 有值；
 *          sample_flags：bit0=valid，bit1=is_array，bit2=error 非空。
 *          raw 字节在 invalid 样本中也保留；数组物理值写 elements，
 *          标量写 value。计数/长度字段为 u16（DTO 切片与 ECU 字符串
 *          实际不可能超过 65535）。
 */
[[nodiscard]] inline std::vector<std::byte> EncodeXcpDaqFrame(
    const MeasurementFrame& frame) {
    std::vector<std::byte> out;
    // ---- 帧头（§4.3）----
    daq_frame_detail::AppendU16(out, frame.daq_list);
    daq_frame_detail::AppendU8(out, frame.odt);
    std::uint8_t frame_flags = 0;
    if (frame.timestamp_valid) {
        frame_flags |= daq_frame_detail::kFrameFlagTimestampValid;
    }
    if (frame.counter.has_value()) {
        frame_flags |= daq_frame_detail::kFrameFlagCounterPresent;
    }
    daq_frame_detail::AppendU8(out, frame_flags);
    // 单调纳秒为有符号 rep，按补码写 u64，解码端原样还原（往返无损）
    daq_frame_detail::AppendU64(
        out, static_cast<std::uint64_t>(frame.timestamp.count()));
    daq_frame_detail::AppendU64(out, frame.timestamp_raw);
    daq_frame_detail::AppendU8(
        out, static_cast<std::uint8_t>(frame.timestamp_source));
    if (frame.counter.has_value()) {
        daq_frame_detail::AppendU8(out, *frame.counter);
    }
    daq_frame_detail::AppendU8(out, frame.counter_lost_before);
    daq_frame_detail::AppendU16(out, frame.sample_index);
    daq_frame_detail::AppendU16(out, frame.sample_count);
    // variable_count = 本帧样本数，解码端与 Schema 变量数校验一致
    daq_frame_detail::AppendU16(
        out, static_cast<std::uint16_t>(frame.samples.size()));
    // ---- 逐变量段（顺序与 Schema 一致）----
    for (const MeasurementSample& sample : frame.samples) {
        std::uint8_t sample_flags = 0;
        if (sample.valid) {
            sample_flags |= daq_frame_detail::kSampleFlagValid;
        }
        if (sample.is_array) {
            sample_flags |= daq_frame_detail::kSampleFlagIsArray;
        }
        if (!sample.error.empty()) {
            sample_flags |= daq_frame_detail::kSampleFlagHasError;
        }
        daq_frame_detail::AppendU8(out, sample_flags);
        // ECU 内存原始字节：invalid 样本也保留
        daq_frame_detail::AppendU16(
            out, static_cast<std::uint16_t>(sample.raw.size()));
        daq_frame_detail::AppendBytes(out, sample.raw.data(),
                                      sample.raw.size());
        if (sample.valid) {
            if (sample.is_array) {
                // 数组：u16 元素数 + 逐元素物理值（不写标量 value）
                daq_frame_detail::AppendU16(
                    out,
                    static_cast<std::uint16_t>(sample.elements.size()));
                for (const MeasurementValue& element : sample.elements) {
                    daq_frame_detail::AppendPhysicalValue(out, element);
                }
            } else {
                daq_frame_detail::AppendPhysicalValue(out, sample.value);
            }
        }
        if (!sample.error.empty()) {
            // 错误文本：u16 长度 + UTF-8 字节
            daq_frame_detail::AppendU16(
                out, static_cast<std::uint16_t>(sample.error.size()));
            daq_frame_detail::AppendBytes(out, sample.error.data(),
                                          sample.error.size());
        }
    }
    return out;
}

/**
 * @brief 反序列化 xcp-daq-frame/1 消息体（fail-closed，绝不越界读）。
 * @param data 消息体起点指针（size 非 0 时不得为空）。
 * @param size 消息体字节数。
 * @param variable_names Schema 的变量名顺序，数量必须与帧内
 *        variable_count 一致（解码键序，转换工具依赖）。
 * @param out 输出测量帧；入口先重置，失败时内容不完整、禁止使用。
 * @param error 失败时填中文原因；成功时不修改。
 * @return 仅当整帧合法且字节恰好耗尽时返回 true。
 * @details 拒绝情形：长度不足、非法物理值 tag、variable_count 与
 *          variable_names 数量不符、未知 frame_flags/sample_flags
 *          标志位、非法 timestamp_source、尾部多余字节。
 *          样本名取自 variable_names；样本时间戳按生产端约定以帧
 *          时间戳恢复；invalid 样本不读物理值段（value/elements 保持
 *          默认空），与编码端对称。
 */
[[nodiscard]] inline bool DecodeXcpDaqFrame(
    const std::byte* data, std::size_t size,
    const std::vector<std::string>& variable_names, MeasurementFrame& out,
    std::string& error) {
    out = MeasurementFrame{};
    if (data == nullptr && size != 0U) {
        error = "DAQ 帧解码失败: 数据指针为空";
        return false;
    }
    daq_frame_detail::ByteReader reader(data, size);
    // 统一错误前缀，调用点只描述具体字段/变量上下文
    const auto fail = [&error](const std::string& reason) {
        error = "DAQ 帧解码失败: " + reason;
        return false;
    };
    // ---- 帧头 ----
    if (!reader.ReadU16(out.daq_list)) return fail("帧头 daq_list 截断");
    if (!reader.ReadU8(out.odt)) return fail("帧头 odt 截断");
    std::uint8_t frame_flags = 0;
    if (!reader.ReadU8(frame_flags)) return fail("帧头 frame_flags 截断");
    if ((frame_flags & ~(daq_frame_detail::kFrameFlagTimestampValid |
                         daq_frame_detail::kFrameFlagCounterPresent)) != 0U) {
        return fail("未知 frame_flags 标志位: " +
                    std::to_string(static_cast<unsigned>(frame_flags)));
    }
    std::uint64_t timestamp_ns = 0;
    if (!reader.ReadU64(timestamp_ns)) return fail("帧头 timestamp_ns 截断");
    out.timestamp = std::chrono::nanoseconds(
        static_cast<std::chrono::nanoseconds::rep>(timestamp_ns));
    if (!reader.ReadU64(out.timestamp_raw)) {
        return fail("帧头 timestamp_raw 截断");
    }
    std::uint8_t timestamp_source = 0;
    if (!reader.ReadU8(timestamp_source)) {
        return fail("帧头 timestamp_source 截断");
    }
    if (timestamp_source >
        static_cast<std::uint8_t>(MeasurementTimestampSource::Reconstructed)) {
        return fail("非法 timestamp_source: " +
                    std::to_string(static_cast<unsigned>(timestamp_source)));
    }
    out.timestamp_source =
        static_cast<MeasurementTimestampSource>(timestamp_source);
    out.timestamp_valid =
        (frame_flags & daq_frame_detail::kFrameFlagTimestampValid) != 0U;
    if ((frame_flags & daq_frame_detail::kFrameFlagCounterPresent) != 0U) {
        std::uint8_t counter = 0;
        if (!reader.ReadU8(counter)) return fail("帧头 counter 截断");
        out.counter = counter;
    }
    if (!reader.ReadU8(out.counter_lost_before)) {
        return fail("帧头 counter_lost_before 截断");
    }
    if (!reader.ReadU16(out.sample_index)) {
        return fail("帧头 sample_index 截断");
    }
    if (!reader.ReadU16(out.sample_count)) {
        return fail("帧头 sample_count 截断");
    }
    std::uint16_t variable_count = 0;
    if (!reader.ReadU16(variable_count)) {
        return fail("帧头 variable_count 截断");
    }
    if (static_cast<std::size_t>(variable_count) != variable_names.size()) {
        return fail("变量计数不符: 消息内 " +
                    std::to_string(variable_count) + ", Schema " +
                    std::to_string(variable_names.size()));
    }
    // ---- 逐变量段 ----
    for (std::size_t i = 0; i < variable_count; ++i) {
        MeasurementSample sample;
        sample.name = variable_names[i];
        // 生产端样本时间戳恒等于帧时间戳，此处按约定恢复
        sample.timestamp = out.timestamp;
        const std::string context = "变量[" + sample.name + "] ";
        std::uint8_t sample_flags = 0;
        if (!reader.ReadU8(sample_flags)) {
            return fail(context + "sample_flags 截断");
        }
        if ((sample_flags & ~(daq_frame_detail::kSampleFlagValid |
                              daq_frame_detail::kSampleFlagIsArray |
                              daq_frame_detail::kSampleFlagHasError)) != 0U) {
            return fail(context + "未知 sample_flags 标志位: " +
                        std::to_string(static_cast<unsigned>(sample_flags)));
        }
        sample.valid =
            (sample_flags & daq_frame_detail::kSampleFlagValid) != 0U;
        sample.is_array =
            (sample_flags & daq_frame_detail::kSampleFlagIsArray) != 0U;
        const bool has_error =
            (sample_flags & daq_frame_detail::kSampleFlagHasError) != 0U;
        // raw 字节（invalid 样本也保留）
        std::uint16_t raw_size = 0;
        if (!reader.ReadU16(raw_size)) {
            return fail(context + "raw_size 截断");
        }
        const std::byte* raw_bytes = nullptr;
        if (!reader.ReadBytes(raw_size, raw_bytes)) {
            return fail(context + "raw 字节截断");
        }
        sample.raw.resize(raw_size);
        if (raw_size != 0U) {
            std::memcpy(sample.raw.data(), raw_bytes, raw_size);
        }
        // 物理值段：仅 valid 时存在
        if (sample.valid) {
            if (sample.is_array) {
                std::uint16_t element_count = 0;
                if (!reader.ReadU16(element_count)) {
                    return fail(context + "element_count 截断");
                }
                sample.elements.resize(element_count);
                for (std::size_t e = 0; e < element_count; ++e) {
                    std::string reason;
                    if (!daq_frame_detail::ReadPhysicalValue(
                            reader, sample.elements[e], reason)) {
                        return fail(context + "元素 " + std::to_string(e) +
                                    " " + reason);
                    }
                }
            } else {
                std::string reason;
                if (!daq_frame_detail::ReadPhysicalValue(reader, sample.value,
                                                         reason)) {
                    return fail(context + reason);
                }
            }
        }
        // 错误文本段：仅 has_error 时存在
        if (has_error) {
            std::uint16_t len = 0;
            if (!reader.ReadU16(len)) {
                return fail(context + "error 长度截断");
            }
            const std::byte* bytes = nullptr;
            if (!reader.ReadBytes(len, bytes)) {
                return fail(context + "error 内容截断");
            }
            sample.error.assign(reinterpret_cast<const char*>(bytes), len);
        }
        out.samples.push_back(std::move(sample));
    }
    // 尾部不得有多余字节（计数不符/版本混用的兜底防线）
    if (reader.Remaining() != 0U) {
        return fail("尾部多余字节: " +
                    std::to_string(reader.Remaining()) + " 字节");
    }
    return true;
}

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_XCP_MASTER_XCP_DAQ_FRAME_CODEC_HPP_
