/**
 * @file measurement_planner.hpp
 * @brief 测量规划器 `MeasurementPlanner`（v0.4，A2L-free）。
 *
 * 依架构文档 §8/§9 与测量子系统代码增长计划 §5.3：`names[] → MeasurementPlan`，
 * 完成"分组 → 装箱 → 路由"规划，输出可直接喂 `ConfigureDaqListsDynamic`
 * 的 `DaqListSpec[]` 与供 ODT Router 绑定的 `MeasurementRoute[]`。
 */

#ifndef CALMCAR_XCP_MEASUREMENT_MEASUREMENT_PLANNER_HPP_
#define CALMCAR_XCP_MEASUREMENT_MEASUREMENT_PLANNER_HPP_

#include <cstdint>
#include <string>
#include <vector>

#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_result.hpp"
#include "libxcp/protocol_types.hpp"
#include "libxcp/xcp_master.hpp"  // DaqListSpec/DaqOdtSpec/DaqEntrySpec

namespace calmcar::xcp {

/**
 * @brief 单个测量的路由（供 DTO 净荷切片绑定 name）
 * @details (daq_list, odt) + payload_offset 定位净荷内一段；size 为该测量
 *          实占字节数（元素宽度 × 元素数）。回调/转换按 name 索引样本。
 */
struct MeasurementRoute {
    std::string name;             ///< 测量名（回调样本用的键）
    std::uint16_t daq_list{0};    ///< DAQ List 号
    std::uint8_t odt{0};          ///< ODT 号（0 基）
    std::size_t payload_offset{0};  ///< 净荷内字节偏移
    std::size_t size{0};            ///< 实占字节数
    bool is_array{false};           ///< 是否为一条完整数组 Entry
    std::uint8_t element_count{1};  ///< 数组元素数（标量固定为 1）
    std::uint8_t element_size_bytes{0};  ///< 单元素实占字节数
    /// DAQ Packed Mode 下，同一测量相邻两个采样之间的字节间隔（B4）
    /// @details 0 表示非 packed（一个 DTO 只有一个采样）。element-grouped
    ///          时为该 Entry 自身宽度；event-grouped 时为整个 ODT 单采样宽度
    ///          （同 ODT 内各测量按采样组连续排列）。
    std::size_t packed_stride{0};
};

/**
 * @brief 一次 Build 的完整规划结果
 * @details daq_lists 可直接喂 `XcpMaster::ConfigureDaqListsDynamic`；
 *          routes 与 daq_lists 的 (daq_list, odt, 净荷偏移) 一一对应、可回查 name。
 */
struct MeasurementPlan {
    std::vector<DaqListSpec> daq_lists;   ///< 直接可喂 ConfigureDaqListsDynamic
    std::vector<MeasurementRoute> routes;  ///< ODT Router 绑定 name 用
};

/**
 * @brief 变量名列表 → 完整 DAQ 规划（分组/装箱/路由一次成型）
 * @details 装箱策略（架构文档 §9，确定性、不最优）：
 *          1. 按 event_channel 分组（`0=不由通道触发` 单独成组）；
 *          2. 保持用户变量顺序；
 *          3. 顺序填充当前 ODT；单条目入门即超 `max_dto - timestamp_bytes`
 *             时报 `DaqConfigurationError`；
 *          4. 超限开新 ODT；一个变量**不跨 ODT**；一个 Entry = 一个 Measurement；
 *          5. 需要多 ODT/多 List 时校验 Slave 容量（由调用方在 v0.5 会话层核对
 *             `QueryDaqProcessorInfo`/`QueryDaqListInfo`；本类只做确定性装箱）。
 */
class MeasurementPlanner {
public:
    /**
     * @brief 构造规划器
     * @param database 核心窄接口视图（适配器提供；生命周期须长于本对象）
     * @param max_dto  会话 MAX_DTO（来自 `GetSessionParameters().max_dto`）
     * @param address_granularity 会话 AG（来自 `GetSessionParameters()`）
     * @param timestamp_bytes `DaqTimestampBytesCached()` 缓存（0=无/未知，不猜）
     * @param daq_capabilities 已核验的 Entry 粒度/长度与数组准入；默认拒绝数组
     * @param dto_counter 规划出的每个 DAQ List 是否置
     *        `DaqListModeBit::kDtoCounter`（默认 false 保持既有行为；
     *        实际是否生效仍须由会话回读 `GET_DAQ_LIST_MODE` 确认）
     * @param counter_header_bytes 计数器**额外占用**的信封字节数（0 或 1）：
     *        识别字段模式 `RelativeWordAligned` 时 CTR 取代 FILL 字节、不占
     *        额外长度，故为 0；其余模式为 1。与 `dto_counter` 分开传是因为
     *        “是否置位”与“是否多占一字节”是两件事
     * @param packed_mode DAQ Packed Mode 的打包方式（B4，默认不打包）；
     *        packed 时每个 ODT 的净荷容量按**单采样宽度 × 采样数**计
     * @param packed_sample_count 一帧打包的采样数（仅 packed 有意义，
     *        合法范围 [2, 0xFFFF]；非法值由本类拒绝）
     * @param min_daq 可配置 DAQ List 的起始编号（规范：可配置列表编号区间为
     *        `[MIN_DAQ, MAX_DAQ-1]`，动态模式下 `MAX_DAQ == MIN_DAQ + 数量`）。
     *        规划结果按 `min_daq, min_daq+1, ...` 顺序编号；默认 0 保持既有
     *        行为（批次 F2）
     */
    explicit MeasurementPlanner(
        const IMeasurementDatabase& database, std::uint16_t max_dto,
        AddressGranularity address_granularity, std::size_t timestamp_bytes = 0,
        std::size_t identification_bytes = 1,
        MeasurementDaqCapabilities daq_capabilities = {},
        bool dto_counter = false, std::size_t counter_header_bytes = 0,
        DaqPackedMode packed_mode = DaqPackedMode::NotPacked,
        std::uint16_t packed_sample_count = 1, std::uint16_t min_daq = 0);
    ~MeasurementPlanner();

    MeasurementPlanner(const MeasurementPlanner&) = delete;
    MeasurementPlanner& operator=(const MeasurementPlanner&) = delete;

    /// @brief 变量名列表 → 完整规划；任一符号未找到/歧义/无法装箱 → 返回错误
    [[nodiscard]] MeasurementResult<MeasurementPlan> Build(
        const std::vector<std::string>& names) const;

private:
    const IMeasurementDatabase& m_database_;  ///< 只读窄接口视图（非拥有）
    std::uint16_t m_max_dto_{0};              ///< 会话 MAX_DTO
    std::size_t m_ag_bytes_{1};               ///< AG 字节数（AgToBytes）
    std::size_t m_timestamp_bytes_{0};        ///< 信封时间戳头字节（0=无）
    std::size_t m_identification_bytes_{1};  ///< 识别字段头宽
    MeasurementDaqCapabilities m_daq_capabilities_{};  ///< 已核验的 Entry 限制
    bool m_dto_counter_{false};  ///< 是否请求 DTO 计数器（Prepare 前配置）
    std::size_t m_counter_header_bytes_{0};  ///< 计数器额外信封字节（0/1）
    /// DAQ Packed Mode 的打包方式（B4）；`NotPacked` 时与既有行为完全一致
    DaqPackedMode m_packed_mode_{DaqPackedMode::NotPacked};
    /// 一帧打包的采样数（`m_packed_mode_ == NotPacked` 时固定按 1 处理）
    std::uint16_t m_packed_sample_count_{1};
    /// @brief 可配置 DAQ List 的起始编号（MIN_DAQ）
    /// @details 规划出的列表按 `m_min_daq_, m_min_daq_+1, ...` 连续编号，
    ///          与 Slave 的可配置编号区间 `[MIN_DAQ, MAX_DAQ-1]` 对齐
    ///          （批次 F2 / 规范 L4930-4936）
    std::uint16_t m_min_daq_{0};
};

}  // namespace calmcar::xcp

#endif  // CALMCAR_XCP_MEASUREMENT_MEASUREMENT_PLANNER_HPP_