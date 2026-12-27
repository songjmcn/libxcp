#include "a2l/event_bound_measurement_database.hpp"

#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_result.hpp"
#include "libxcp/measurement/measurement_types.hpp"

namespace calmcar::xcp {

EventBoundMeasurementDatabase::EventBoundMeasurementDatabase(
    IMeasurementDatabase& inner, MeasurementEventBindingCandidates bindings)
    : m_inner_(inner), m_bindings_(std::move(bindings)) {}

MeasurementResult<MeasurementSymbolInfo> EventBoundMeasurementDatabase::Find(
    std::string_view name) const {
    MeasurementResult<MeasurementSymbolInfo> result = m_inner_.Find(name);
    if (!result.HasValue()) {
        return result;
    }

    const std::string key(name);
    const auto binding = m_bindings_.find(key);
    if (binding == m_bindings_.end() || binding->second.empty()) {
        return MeasurementError{MeasurementErrorCode::InvalidLayout,
                                "测量缺少显式 DAQ 事件通道绑定", key};
    }

    std::set<std::uint64_t> distinct_channels(binding->second.begin(),
                                              binding->second.end());
    if (distinct_channels.size() != 1U) {
        return MeasurementError{MeasurementErrorCode::InvalidLayout,
                                "测量事件通道绑定缺失或存在歧义", key};
    }
    const std::uint64_t channel = *distinct_channels.begin();
    if (channel > std::numeric_limits<std::uint16_t>::max()) {
        return MeasurementError{MeasurementErrorCode::InvalidLayout,
                                "测量事件通道超出 uint16_t 范围", key};
    }

    MeasurementSymbolInfo info = result.Value();
    info.event_channel = static_cast<std::uint16_t>(channel);
    return info;
}

MeasurementResult<MeasurementValue> EventBoundMeasurementDatabase::ToPhysical(
    std::string_view name, BytesView raw) const {
    return m_inner_.ToPhysical(name, raw);
}

MeasurementResult<MeasurementValue>
EventBoundMeasurementDatabase::ToPhysicalElement(
    std::string_view name, std::uint64_t element_index, BytesView raw) const {
    const MeasurementResult<MeasurementSymbolInfo> info = Find(name);
    if (!info.HasValue()) return info.ErrorInfo();
    if (!info.Value().is_array || element_index >= info.Value().element_count) {
        return MeasurementError{MeasurementErrorCode::InvalidLayout,
                                "数组元素索引超出已绑定 A2L 布局",
                                std::string{name}};
    }
    if (raw.size() != info.Value().element_size_bytes) {
        return MeasurementError{MeasurementErrorCode::RawSizeMismatch,
                                "数组元素原始长度与元素宽度不匹配",
                                std::string{name}};
    }
    return m_inner_.ToPhysicalElement(name, element_index, raw);
}


}  // namespace calmcar::xcp
