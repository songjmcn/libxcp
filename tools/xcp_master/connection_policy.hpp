#ifndef LIBXCP_TOOLS_XCP_MASTER_CONNECTION_POLICY_HPP_
#define LIBXCP_TOOLS_XCP_MASTER_CONNECTION_POLICY_HPP_

/**
 * @file connection_policy.hpp
 * @brief 连接生命周期相关的纯逻辑：端点参数校验、状态栏文案、save 来源规则、
 *        链路健康判定（连续失败计数 / 边沿触发）。
 *
 * @details 本文件不触碰网络与线程，全部为可脱离真实 ECU 单测的纯函数/纯状态
 *          对象。编排逻辑（状态机、连接流水线、健康监控线程）见
 *          `connection_controller.hpp`。
 */

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace calmcar::xcp::tools {

// ---------------------------------------------------------------------------
// 常量（与方案 §6.4 保持一致）
// ---------------------------------------------------------------------------

/** @brief 健康监控线程快查 Transport 关闭标志的间隔（毫秒）。 */
inline constexpr int kHealthFastTickMs = 200;

/** @brief 健康监控线程向 worker 入队 GET_STATUS 探活的周期（毫秒）。 */
inline constexpr int kProbeIntervalMs = 1000;

/** @brief 连续探活失败达到该次数才判定链路丢失（防忙从站瞬态误报）。 */
inline constexpr int kProbeFailureThreshold = 2;

/// @brief 连接状态（UI 线程原子读，worker 线程写；链路丢失由健康线程写）。
enum class ConnectionState {
    Disconnected,   ///< 未连接（初始状态 / 主动断开 / 异常断开）
    Connecting,     ///< 连接流水线执行中
    Connected,      ///< 已连接（可收发命令、采样）
    Disconnecting,  ///< 主动断开中
};

// ---------------------------------------------------------------------------
// endpoint 命令参数解析 / 校验（方案 §7.2）
// ---------------------------------------------------------------------------

/// @brief `endpoint <host> <port>` 的参数解析结果。
struct EndpointArguments {
    bool ok{false};          ///< 参数是否合法
    std::string host;        ///< 解析出的主机（仅 ok 时有效）
    std::uint16_t port{0};   ///< 解析出的端口（仅 ok 时有效）
    std::string error;       ///< 失败原因（仅 !ok 时非空）
};

/**
 * @brief 解析并校验 `endpoint` 命令的两个参数（host、port）。
 * @param args 去掉命令名后的参数列表；长度必须恰为 2。
 * @return 解析结果；失败时 error 给出可直接显示给用户的原因。
 * @details 规则与 CLI 一致：host/port 必须成对出现；host 非空；port 必须是
 *          1..65535 的十进制整数（0、负数、非数字、溢出一律拒绝）；不对 host
 *          做 IPv4 字面量强校验（`--host` 现状同样接受主机名）。
 */
[[nodiscard]] inline EndpointArguments ParseEndpointArguments(
    const std::vector<std::string>& args) {
    EndpointArguments result;
    if (args.size() < 2U) {
        result.error = "host 与 port 必须成对出现（用法: endpoint <host> <port>）";
        return result;
    }
    if (args.size() > 2U) {
        result.error = "参数过多（用法: endpoint [host port]）";
        return result;
    }
    if (args[0].empty()) {
        result.error = "host 不能为空";
        return result;
    }
    const std::string_view port_text = args[1];
    if (port_text.empty()) {
        result.error = "port 必须是 1..65535 的整数";
        return result;
    }
    std::uint32_t parsed = 0;
    for (const char ch : port_text) {
        if (ch < '0' || ch > '9') {
            result.error = "port 必须是 1..65535 的整数";
            return result;
        }
    }
    const auto begin = port_text.data();
    const auto end = port_text.data() + port_text.size();
    const auto conversion = std::from_chars(begin, end, parsed);
    if (conversion.ec != std::errc{} || conversion.ptr != end || parsed == 0U ||
        parsed > 65535U) {
        result.error = "port 必须是 1..65535 的整数";
        return result;
    }
    result.ok = true;
    result.host = args[0];
    result.port = static_cast<std::uint16_t>(parsed);
    return result;
}

// ---------------------------------------------------------------------------
// 自动恢复采样的端点一致性判定（B2 修复）
// ---------------------------------------------------------------------------

/**
 * @brief 采样会话所属端点的指纹（host/port/transport 三元组）。
 * @details 断开时记录「采样会话是在哪个端点上建立的」，重连成功后用它与当前
 *          生效端点比对，决定是否允许自动恢复采样。纯值语义拷贝，不持有任何
 *          指针/引用，避免悬空。host/port 由 A2L 提供时可为空/0，照实记录。
 */
struct EndpointFingerprint {
    std::string host;        ///< 目标主机（TCP 端点来自 A2L 时可为空）
    std::uint16_t port{0};   ///< 目标端口（由 A2L 提供时可为 0）
    std::string transport;   ///< 传输类别：`"udp"` 或 `"tcp"`
};

/**
 * @brief 判定重连成功后是否允许自动恢复采样（B2 修复的核心纯函数）。
 * @param recorded 断开时记录的采样会话端点指纹；无记录为 std::nullopt。
 * @param current  重连成功后当前生效端点的指纹；无生效端点为 std::nullopt。
 * @return 仅当两者都有值且 host/port/transport 三元组完全一致时返回 true。
 * @details 任一侧缺失（无记录 / 无生效端点）一律返回 false（保守不自动恢复）；
 *          端点变化（host/port/transport 任一不同）返回 false，避免把上一个
 *          ECU 的 FREE_DAQ 授权误用到新 ECU。本函数不触碰网络与线程，可单测。
 */
[[nodiscard]] inline bool ShouldAutoResumeOnEndpoint(
    const std::optional<EndpointFingerprint>& recorded,
    const std::optional<EndpointFingerprint>& current) {
    if (!recorded.has_value() || !current.has_value()) return false;
    return recorded->host == current->host &&
           recorded->port == current->port &&
           recorded->transport == current->transport;
}

// ---------------------------------------------------------------------------
// 状态栏连接状态文案（方案 §8.3）
// ---------------------------------------------------------------------------

/**
 * @brief 状态栏连接状态文案的输入快照。
 * @details 全部字段由调用方在读取 controller 原子状态后拷贝填入，纯值语义，
 *          便于单测构造。
 */
struct ConnectionStatusInput {
    ConnectionState state{ConnectionState::Disconnected};  ///< 当前状态
    std::string host;                       ///< 端点主机（待生效或已生效）
    std::uint16_t port{0};                  ///< 端点端口
    bool endpoint_known{false};             ///< host+port 是否完整已知
    std::string transport;                  ///< 已连接时的传输类别（TCP/UDP）
    std::string loss_reason;                ///< 最近异常断开原因；空表示非异常断开
};

/**
 * @brief 生成状态栏的连接状态文案。
 * @param input 状态与端点信息快照。
 * @return 可直接显示的单行文本（仅状态片段，不含其它状态栏元素）。
 * @details 规则（方案 §8.3）：
 *          - Disconnected：异常断开（loss_reason 非空）显示「连接丢失：原因；
 *            F9 重连」；否则端点已知显示目标 host:port，未知显示「端点待嗅探」；
 *          - Connecting / Disconnecting：固定「连接中…」/「断开中…」；
 *          - Connected：显示「已连接 host:port」并在有值时附传输类别。
 */
[[nodiscard]] inline std::string FormatConnectionStatus(
    const ConnectionStatusInput& input) {
    switch (input.state) {
        case ConnectionState::Connecting:
            return "连接中…";
        case ConnectionState::Disconnecting:
            return "断开中…";
        case ConnectionState::Connected: {
            std::string text = "已连接 " + input.host + ":" +
                               std::to_string(input.port);
            if (!input.transport.empty()) {
                text += "（" + input.transport + "）";
            }
            return text;
        }
        case ConnectionState::Disconnected:
        default:
            break;
    }
    if (!input.loss_reason.empty()) {
        return "未连接（连接丢失：" + input.loss_reason + "；F9 重连）";
    }
    if (input.endpoint_known) {
        return "未连接（目标 " + input.host + ":" +
               std::to_string(input.port) + "）";
    }
    return "未连接（端点待嗅探）";
}

// ---------------------------------------------------------------------------
// save 的 connection 来源规则（方案 §9.3）
// ---------------------------------------------------------------------------

/// @brief save 时 connection 段的取值来源。
enum class ConnectionSource {
    Effective,  ///< 有最近成功连接快照 → 写「实际生效值」
    Request,    ///< 没有快照 → 写「请求原值」
};

/**
 * @brief 选择 save 的 connection 来源。
 * @param has_effective 是否存在最近一次成功连接快照。
 * @return 有快照用 Effective，否则用 Request。
 * @details 两个来源绝不混合，避免工程文件出现不一致组合。
 */
[[nodiscard]] inline ConnectionSource ChooseConnectionSource(
    bool has_effective) noexcept {
    return has_effective ? ConnectionSource::Effective
                         : ConnectionSource::Request;
}

// ---------------------------------------------------------------------------
// 链路健康判定（方案 §6.4）
// ---------------------------------------------------------------------------

/**
 * @brief 链路健康判定纯状态机（连续探活失败计数 + 边沿触发）。
 * @details 把「连续失败 2 次 → 判定丢失，且只告警一次」的规则从线程与 I/O 中
 *          抽出，便于单测。状态迁移：
 *          - OnSuccess()：清零计数并清边沿锁存（重新武装）；
 *          - OnFailure()：计数 +1，首次达到阈值时返回 true（触发告警）并锁存；
 *            已判定丢失后的再次失败不再返回 true；
 *          - OnSkipped()：入队被拒（worker 忙）不计失败，状态不变。
 */
class LinkHealthPolicy {
public:
    /** @brief 探活成功 / 用户命令成功：清零连续失败，重新武装边沿。 */
    void OnSuccess() noexcept {
        consecutive_failures_ = 0;
        lost_ = false;
    }

    /**
     * @brief 记录一次探活失败。
     * @return true 表示本次失败使连续失败首次达到阈值（边沿触发，仅一次）。
     */
    bool OnFailure() noexcept {
        if (lost_) return false;
        ++consecutive_failures_;
        if (consecutive_failures_ >= kProbeFailureThreshold) {
            lost_ = true;
            return true;
        }
        return false;
    }

    /** @brief 探活入队被拒：跳过本轮，不计失败（状态不变）。 */
    void OnSkipped() noexcept {}

    /// @brief 当前连续失败次数。
    [[nodiscard]] int ConsecutiveFailures() const noexcept {
        return consecutive_failures_;
    }

    /// @brief 是否已判定链路丢失（边沿锁存）。
    [[nodiscard]] bool Lost() const noexcept { return lost_; }

private:
    int consecutive_failures_{0};  ///< 连续探活失败次数
    bool lost_{false};             ///< 是否已判定丢失（边沿锁存）
};

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_XCP_MASTER_CONNECTION_POLICY_HPP_
