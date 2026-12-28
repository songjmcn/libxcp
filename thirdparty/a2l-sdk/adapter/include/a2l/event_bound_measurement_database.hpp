#ifndef LIBXCP_MEASUREMENT_ADAPTER_EVENT_BOUND_MEASUREMENT_DATABASE_HPP_
#define LIBXCP_MEASUREMENT_ADAPTER_EVENT_BOUND_MEASUREMENT_DATABASE_HPP_

/**
 * @file event_bound_measurement_database.hpp
 * @brief 为测量数据库附加显式校验的事件绑定（A2L 适配层，非核心）。
 */

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_result.hpp"

#include "libxcp/a2l/a2l_export.h"

namespace calmcar::xcp {

/// @brief 显式收集的 A2L/应用事件通道候选值。
/// @details 使用 uint64_t 保留原值；超范围候选必须拒绝，不得截断。
using MeasurementEventBindingCandidates =
    std::map<std::string, std::vector<std::uint64_t>>;

/// @brief 为测量数据库附加显式校验的事件绑定。
/// @details 缺少或冲突的绑定会使 Find() 失败；事件通道 0 是有效值。
class LIBXCP_A2L_API EventBoundMeasurementDatabase final : public IMeasurementDatabase {
public:
    EventBoundMeasurementDatabase(IMeasurementDatabase& inner,
                                  MeasurementEventBindingCandidates bindings);

    MeasurementResult<MeasurementSymbolInfo> Find(
        std::string_view name) const override;
    MeasurementResult<MeasurementValue> ToPhysical(
        std::string_view name, BytesView raw) const override;
    MeasurementResult<MeasurementValue> ToPhysicalElement(
        std::string_view name, std::uint64_t element_index,
        BytesView raw) const override;

private:
    IMeasurementDatabase& m_inner_;
    MeasurementEventBindingCandidates m_bindings_;
};

}  // namespace calmcar::xcp

#endif  // LIBXCP_MEASUREMENT_ADAPTER_EVENT_BOUND_MEASUREMENT_DATABASE_HPP_
