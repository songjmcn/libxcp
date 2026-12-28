/**
 * @file mcap_recorder.hpp
 * @brief DAQ 事件通道 MCAP 异步录制器公开接口（设计 §3.2，pimpl）。
 *
 * 把 DAQ 运行期 event channel 的测量帧异步落盘为自描述 `.mcap`：
 * 每条样本同时保存 ECU 内存原始字节(raw) + 换算后物理值 + A2L 内存元数据。
 * 录制线程独立于 DAQ 解码 worker，经有界队列交接（队满丢最旧帧并计数，
 * 不阻塞解码）；消息体用 `xcp_daq_frame_codec.hpp` 的 xcp-daq-frame/1 布局。
 *
 * 线程模型：
 * - `Open`/`Stop`/`Running` 由命令线程调用；`Push` 由 DAQ worker 线程调用。
 * - `Push` 非阻塞：仅互斥锁保护的入队操作，不做任何磁盘 I/O。
 * - `Stop` 幂等：停线程、排空队列、关闭文件（写 summary/footer）并返回统计；
 *   析构兜底调用 `Stop`。写盘错误时录制自动停止（terminate 截断，不写
 * footer）， 错误文本经 `RecorderStats.last_error` 上报。
 *
 * 本头文件**不暴露任何 mcap 头**（pimpl）；mcap 实现仅在 mcap_recorder.cpp。
 * 录制器不依赖 a2l 库：变量元数据由 main.cpp 从 SymbolInfo 解析后填入
 * `RecordedVariableMeta`。
 *
 * 设计：code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md §3.2/§3.3/§4。
 */

#ifndef LIBXCP_TOOLS_XCP_MASTER_MCAP_RECORDER_HPP_
#define LIBXCP_TOOLS_XCP_MASTER_MCAP_RECORDER_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "libxcp/measurement/measurement_sample.hpp"

namespace calmcar::xcp::tools {

/**
 * @brief 单个变量的 A2L 内存元数据（main.cpp 从 SymbolInfo 解析填充）。
 * @details 录制器不依赖 a2l 库；本结构逐字段写入 Schema JSON 的 variables[]
 *          （设计 §4.2），供离线重新换算与溯源。数值字段给出默认值，避免
 *          聚合初始化遗漏字段时读到不确定值。
 */
struct RecordedVariableMeta {
    std::string name;                     ///< 规范名 module::name
    std::string module_name;              ///< 所属 A2L MODULE 名
    std::string description;              ///< A2L 描述文本
    std::uint64_t address = 0;            ///< ECU_ADDRESS 原值（不乘 AG）
    std::uint8_t address_extension = 0;   ///< 地址扩展（ECU_ADDRESS_EXTENSION）
    std::string data_type;                ///< AsamDataTypeName() 文本
    std::uint8_t element_size_bytes = 0;  ///< 单元素字节数
    std::vector<std::uint64_t> dimensions;  ///< 数组维度；空=标量
    std::string byte_order;                 ///< "MsbFirst"/"MsbLast"
    std::string array_order;                ///< 数组存储序（如 RowMajor）
    std::uint64_t bit_mask = 0;             ///< 位掩码（0=无）
    std::optional<std::uint32_t>
        daq_bit_offset;              ///< DAQ 位偏移（无则 nullopt）
    std::string conversion_json;     ///< ConversionInfo 的 JSON 文本
    std::string ref_memory_segment;  ///< 引用的内存段名
    std::string
        memory_segment_json;   ///< MemorySegmentInfo 的 JSON 文本（可空）
    bool have_limit = false;   ///< 是否有物理上下限
    double lower_limit = 0.0;  ///< 物理下限（have_limit 时有效）
    double upper_limit = 0.0;  ///< 物理上限（have_limit 时有效）
    std::uint16_t event_channel = 0;  ///< 所属 event channel 号
};

/**
 * @brief 单个 event channel 的 A2L 元数据（main.cpp 从 DaqEventExpectation 填）。
 * @details 用于 Channel.metadata 的事件归组信息（设计 §4.1）：event_name/
 *          event_short_name/event_type/time_cycle/time_unit/max_daq_list。
 *          均为 A2L/XCP 原始码，不做单位换算（仓库暂无 TIME_UNIT 码表）。
 */
struct RecordedEventMeta {
    std::string name;               ///< EVENT_CHANNEL 名字
    std::string short_name;         ///< A2L 短名
    std::uint8_t type = 1;          ///< 1=DAQ 2=STIM 3=DAQ_STIM（原始码）
    std::uint8_t max_daq_list = 0;  ///< MAX_DAQ_LIST（0xFF=无限制）
    std::uint8_t time_cycle = 0;    ///< TIME_CYCLE 原始码
    std::uint8_t time_unit = 0;     ///< TIME_UNIT 原始码
};

/**
 * @brief 录制描述：record start 时在命令线程一次性构建。
 * @details Open 时深拷贝保存；录制线程只读。variables 的键为规范名，
 *          首帧 samples 顺序即 Schema variables 顺序（设计 §4.2）。
 *          events 为通道号→事件元数据（可选；缺失时 channel metadata
 *          仅含可推导的 event_channel/daq_list/odt 子集）。
 */
struct RecorderDescription {
    std::unordered_map<std::string, RecordedVariableMeta>
        variables;         ///< 规范名→元数据
    std::unordered_map<std::uint16_t, RecordedEventMeta>
        events;            ///< 通道号→事件元数据（设计 §4.1）
    std::string endpoint;  ///< CurrentEndpointDescription()
    std::string a2l_path;  ///< A2L 文件路径（附件名取其文件名）
    std::string
        session_json;  ///< max_dto/AG/byte_order/runtime profile 事实 JSON
    std::string a2l_attachment;  ///< A2L 文件原始文本（读失败则空，跳过附件）
};

/**
 * @brief 录制统计（Stop 返回；record status/stop 展示）。
 */
struct RecorderStats {
    std::uint64_t frames_written = 0;  ///< 成功写入的帧数
    std::uint64_t frames_dropped = 0;  ///< 队列满丢弃计数（丢最旧）
    std::uint64_t channels_created =
        0;                   ///< 惰性创建的 channel 数（每 ODT 一个）
    std::string last_error;  ///< 写盘错误（空=正常）
};

/**
 * @brief MCAP 异步录制器（pimpl，头文件不暴露 mcap）。
 * @details 生命周期：构造 → Open（启动录制线程）→ 若干 Push → Stop（收尾）。
 *          不可拷贝/不可移动（含 unique_ptr 成员且声明了析构）。
 *          Stop 后允许再次 Open（每次 Open 新建写入器实例，统计清零）。
 */
class McapRecorder {
public:
    /**
     * @brief 构造录制器（尚未打开文件）。
     * @param queue_capacity 有界队列容量（帧数）；0 按 1 处理。默认 4096。
     */
    explicit McapRecorder(std::size_t queue_capacity = 4096);

    /// @brief 析构兜底：若仍在录制则调用 Stop 安全收尾。
    ~McapRecorder();

    /**
     * @brief 打开文件并启动录制线程。
     * @param path 目标 .mcap 路径（原样使用，不建目录、不补扩展名）。
     * @param desc 录制描述（深拷贝保存）。
     * @param error 失败时填中文原因。
     * @return 成功 true；文件已存在/目录无效/打开失败/已在录制返回 false。
     * @details fail-closed：目标文件已存在一律拒绝，不覆盖。成功后先写
     *          Metadata(xcp_master.recording) 与非空 A2L
     * Attachment，再启动线程。
     */
    [[nodiscard]] bool Open(const std::string& path,
                            const RecorderDescription& desc,
                            std::string& error);

    /**
     * @brief 非阻塞入队（DAQ worker 线程调用）。
     * @param frame 测量帧（深拷贝入队，含 raw 字节）。
     * @details 未运行则忽略；队满丢最旧并计 frames_dropped。
     *          logTime/publishTime 取本调用时刻的系统时钟纳秒。
     */
    void Push(const calmcar::xcp::MeasurementFrame& frame);

    /**
     * @brief 停线程、排空队列、关闭文件（写 summary/footer）；幂等。
     * @return 本次录制统计（含 last_error）。
     * @details 未 Open 时调用安全（返回零统计）；写盘错误路径已 terminate，
     *          此处不再 close。Stop 后迟到的 Push 被忽略。
     */
    RecorderStats Stop();

    /// @brief 是否正在录制（running_ 的线程安全快照）。
    [[nodiscard]] bool Running() const;

private:
    struct Impl;  ///< 实现细节（含 mcap 写入器/线程/队列），定义在 cpp
    std::unique_ptr<Impl> impl_;  ///< pimpl 指针
};

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_XCP_MASTER_MCAP_RECORDER_HPP_
