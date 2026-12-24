#ifndef LIBXCP_TOOLS_XCP_MASTER_CONNECTION_CONTROLLER_HPP_
#define LIBXCP_TOOLS_XCP_MASTER_CONNECTION_CONTROLLER_HPP_

/**
 * @file connection_controller.hpp
 * @brief xcp_master 的连接生命周期编排层（header-only inline）。
 *
 * @details 把原先散落在 main() 里的「嗅探 → A2L 事实 → 传输层选择 → TCP auto
 *          协商 → 构造 XcpMaster → Connect → Bind → 版本取证」整条流水线收拢为
 *          `ConnectionController::Connect()`，并负责：
 *          - 连接状态机（Disconnected/Connecting/Connected/Disconnecting）；
 *          - MeasurementSession + XcpMaster 的所有权（统一重建模型）；
 *          - 主动断开（Disconnect / Shutdown）与异常断开后的清理
 *            （ReleaseAfterLoss）；
 *          - 连接健康监控线程（200ms 快查 Transport 关闭标志 + 1s GET_STATUS
 *            探活，连续两次失败判定链路丢失）。
 *
 * 线程约定：
 * - Connect / Disconnect / SetEndpoint / ReleaseAfterLoss 只在 worker 线程执行；
 * - Cancel() 与 StatusText() 可在 UI/健康线程调用（内部有锁保护）；
 * - 健康监控线程只读原子状态、调用线程安全的只读查询与提交内部命令，绝不
 *   直接调用 XcpMaster 的命令接口；对象释放前必定先 StopHealthMonitor() join。
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "cli_options.hpp"
#include "connection_policy.hpp"
#include "include_resolver.hpp"
#include "project_file.hpp"
#include "transport_sniff.hpp"

#include "libxcp/a2l/a2l_bridge.hpp"
#include "libxcp/a2l_tcp_alignment.hpp"
#include "libxcp/measurement/measurement_database.hpp"
#include "libxcp/measurement/measurement_session.hpp"
#include "libxcp/tcp_framing_candidates.hpp"
#include "libxcp/tcp_framing_negotiation.hpp"
#include "libxcp/tcp_framing_verdict.hpp"
#include "libxcp/tcp_framing_verification.hpp"
#include "libxcp/tcp_transport.hpp"
#include "libxcp/transport_selection.hpp"
#include "libxcp/trusted_a2l_snapshot.hpp"
#include "libxcp/udp_transport.hpp"
#include "libxcp/xcp_master.hpp"

namespace calmcar::xcp::tools {

/**
 * @brief 汇总 A2L 声明的某一类传输端点（迁移自 main.cpp 的同名 helper）。
 * @param info A2L 的 IF_DATA XCP 汇总。
 * @param kind 要汇总的传输类别（TCP 或 UDP）。
 * @return 端点摘要；多个实例按四要素去重，冲突时置 ambiguous。
 */
[[nodiscard]] inline A2lEndpointSummary SummarizeA2lEndpoint(
    const calmcar::xcp::a2l::IfDataXcpInfo& info,
    calmcar::xcp::a2l::TransportEndpoint::Kind kind) {
    std::vector<A2lEndpointDeclaration> declarations;
    for (const auto& endpoint : info.transports) {
        if (endpoint.kind != kind) continue;
        A2lEndpointDeclaration declaration;
        declaration.host = endpoint.remote_host;
        declaration.port = endpoint.remote_port;
        declaration.transport_layer_version = endpoint.version;
        if (endpoint.packet_alignment_declared &&
            endpoint.packet_alignment != 0U)
            declaration.packet_alignment_bits = endpoint.packet_alignment;
        declaration.instance_count =
            endpoint.instance_count == 0U ? 1U : endpoint.instance_count;
        declarations.push_back(std::move(declaration));
    }
    return SummarizeA2lEndpoints(declarations, info.ambiguous);
}

/**
 * @brief 连接生命周期控制器：状态机 + 对象所有权 + 连接流水线 + 健康监控。
 *
 * @details 由 CliApp 持有；构造后处于 Disconnected，不发起任何网络 I/O
 *          （启动离线进界面）。每次 Connect 都新建 MeasurementSession 与
 *          XcpMaster（统一重建模型），旧对象在 Disconnect/ReleaseAfterLoss 释放。
 */
class ConnectionController {
public:
    /**
     * @brief 构造控制器（不发起连接）。
     * @param startup_options CLI/工程配置合并后的只读选项快照。
     * @param event_bound_database 已绑定 DAQ 事件候选的测量数据库（A2L 事实）。
     * @param bridge A2L 桥接对象（寿命由调用方保证覆盖控制器）。
     * @param a2l_snapshot 受控 A2L 快照（可为 nullptr；用于 TCP alignment 原文核对）。
     * @param say 结果/日志面板输出回调（线程安全由 CliApp 的 Say 保证）。
     * @param control_cancel 控制类命令置位的取消标志（UI→worker 共享）。
     * @param submit_command 命令入队桥：`(命令文本, 是否 control 类) -> 是否受理`。
     */
    ConnectionController(const Options& startup_options,
                         calmcar::xcp::IMeasurementDatabase& event_bound_database,
                         const calmcar::xcp::a2l::A2lBridge& bridge,
                         const calmcar::xcp::TrustedA2lSnapshot* a2l_snapshot,
                         std::function<void(const std::string&)> say,
                         const std::atomic<bool>& control_cancel,
                         std::function<bool(const std::string&, bool)>
                             submit_command)
        : options_(startup_options),
          event_bound_database_(event_bound_database),
          bridge_(bridge),
          a2l_snapshot_(a2l_snapshot),
          say_(std::move(say)),
          control_cancel_(control_cancel),
          submit_command_(std::move(submit_command)),
          pending_request_(startup_options.transport_request) {}

    /**
     * @brief 析构：已连接时尽力断开（幂等；重复调用无副作用）。
     */
    ~ConnectionController() { Shutdown(); }

    ConnectionController(const ConnectionController&) = delete;
    ConnectionController& operator=(const ConnectionController&) = delete;

    // ------------------------------------------------------------------
    // 状态机与连接流水线
    // ------------------------------------------------------------------

    /**
     * @brief 执行完整连接流水线（§5）：嗅探→选择→构造→Connect→Bind→取证。
     * @return 成功进入 Connected 返回 true；失败/取消返回 false 并保持界面可用。
     * @details 只在 worker 线程调用。失败不抛异常（内部捕获并 Say）。
     */
    bool Connect() {
        ConnectionState expected = ConnectionState::Disconnected;
        if (!state_.compare_exchange_strong(expected, ConnectionState::Connecting,
                                            std::memory_order_acq_rel)) {
            if (expected == ConnectionState::Connected) {
                Say("已连接；如需重连请用 reconnect。");
            } else {
                Say("连接正在进行中，请稍候。");
            }
            return false;
        }
        {
            std::lock_guard lock(loss_mutex_);
            last_loss_reason_.clear();
        }
        Say("开始连接…");
        if (!ConnectPipeline()) {
            StopHealthMonitor();
            ReleaseObjects();
            state_.store(ConnectionState::Disconnected,
                         std::memory_order_release);
            return false;
        }
        {
            std::lock_guard lock(loss_mutex_);
            last_loss_reason_.clear();
        }
        state_.store(ConnectionState::Connected, std::memory_order_release);
        StartHealthMonitor();
        return true;
    }

    /**
     * @brief 主动断开（§6.1）：停会话 → DISCONNECT → 释放对象 → Disconnected。
     * @details 非 Connected 时幂等返回。`effective_` 保留（save 仍可写最近成功
     *          快照）。只在 worker 线程调用。
     */
    void Disconnect() {
        ConnectionState expected = ConnectionState::Connected;
        if (!state_.compare_exchange_strong(expected, ConnectionState::Disconnecting,
                                            std::memory_order_acq_rel)) {
            return;
        }
        // 先停健康线程（join），保证后续释放对象时没有线程仍在读取它们。
        StopHealthMonitor();
        if (session_ != nullptr && session_->Running()) {
            try {
                session_->Stop();
            } catch (const std::exception& error) {
                Say(std::string("采样停止错误: ") + error.what());
            }
        }
        if (master_ != nullptr) {
            try {
                master_->Disconnect();
            } catch (const std::exception& error) {
                Say(std::string("XCP DISCONNECT 警告: ") + error.what());
            }
        }
        ReleaseObjects();
        state_.store(ConnectionState::Disconnected, std::memory_order_release);
        Say("已断开。");
    }

    /**
     * @brief 异常断开后的 worker 清理（§6.4）：join 健康线程 + 释放对象。
     * @details 状态已由健康判定路径置为 Disconnected；幂等。
     */
    void ReleaseAfterLoss() {
        StopHealthMonitor();
        ReleaseObjects();
        state_.store(ConnectionState::Disconnected, std::memory_order_release);
    }

    /**
     * @brief 退出清理：已连接则 Disconnect，幂等（析构安全）。
     */
    void Shutdown() {
        if (state_.load(std::memory_order_acquire) == ConnectionState::Connected) {
            Disconnect();
        }
    }

    /**
     * @brief UI/其它线程请求取消当前在途操作（线程安全）。
     * @details 对已发布的 master_ 调 CancelPendingOperation()；阻塞中的 Connect
     *          会以 Cancelled 唤醒。未连接或无在途操作时无副作用。
     */
    void Cancel() {
        std::lock_guard lock(object_mutex_);
        if (master_ != nullptr) {
            master_->CancelPendingOperation();
        }
    }

    // ------------------------------------------------------------------
    // 端点重配置（§7）
    // ------------------------------------------------------------------

    /**
     * @brief 仅 Disconnected 状态允许修改待生效端点。
     * @param host 目标主机（非空）。
     * @param port 目标端口（1..65535）。
     * @return 已更新返回 true；状态不允许或参数非法返回 false（配置不变）。
     * @details 更新成功会清空 `effective_`（旧快照不再代表目标）。只在 worker
     *          线程调用。
     */
    bool SetEndpoint(std::string_view host, std::uint16_t port) {
        if (state_.load(std::memory_order_acquire) !=
            ConnectionState::Disconnected) {
            Say("已连接或正在切换连接状态，不能修改端点；请先 disconnect（F10）"
                "再修改。");
            return false;
        }
        if (host.empty() || port == 0U) {
            Say("端点参数无效：host 不能为空，port 必须在 1..65535。");
            return false;
        }
        {
            std::lock_guard lock(data_mutex_);
            pending_request_.host = std::string(host);
            pending_request_.port = port;
            effective_.reset();
        }
        Say("端点已更新为 " + std::string(host) + ":" + std::to_string(port) +
            "；connect 后生效。");
        return true;
    }

    // ------------------------------------------------------------------
    // 查询（状态栏 / 命令 / save）
    // ------------------------------------------------------------------

    /// @brief 当前连接状态（原子读）。
    [[nodiscard]] ConnectionState State() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    /// @brief 是否已连接。
    [[nodiscard]] bool IsConnected() const noexcept {
        return State() == ConnectionState::Connected;
    }

    /**
     * @brief 当前是否存在会话对象（已连接，或异常断开后尚未清理）。
     */
    [[nodiscard]] bool HasSession() const noexcept {
        return session_ != nullptr;
    }

    /**
     * @brief 访问已连接的 XcpMaster。
     * @throws std::logic_error 未连接（没有 master 对象）时。
     */
    [[nodiscard]] XcpMaster& Master() {
        if (master_ == nullptr) {
            throw std::logic_error("XCP 未连接：请先 connect（F9）。");
        }
        return *master_;
    }

    /**
     * @brief 访问当前 MeasurementSession。
     * @throws std::logic_error 尚未创建会话对象时。
     */
    [[nodiscard]] MeasurementSession& Session() {
        if (session_ == nullptr) {
            throw std::logic_error("XCP 未连接：没有 MeasurementSession。");
        }
        return *session_;
    }

    /// @brief 最近一次成功连接的生效配置快照（worker 线程访问）。
    [[nodiscard]] const std::optional<EffectiveConnection>& Effective()
        const noexcept {
        return effective_;
    }

    /// @brief 待生效的传输层请求（worker 线程访问）。
    [[nodiscard]] const TransportSelectionRequest& PendingRequest()
        const noexcept {
        return pending_request_;
    }

    /// @brief 最近一次异常断开原因（线程安全；状态栏注记用）。
    [[nodiscard]] std::string LastLossReason() const {
        std::lock_guard lock(loss_mutex_);
        return last_loss_reason_;
    }

    /// @brief 当前连接状态文案（线程安全；状态栏用，纯函数生成文本）。
    [[nodiscard]] std::string StatusText() const {
        ConnectionStatusInput input;
        input.state = State();
        input.loss_reason = LastLossReason();
        std::lock_guard lock(data_mutex_);
        if (input.state == ConnectionState::Connected &&
            effective_.has_value()) {
            input.host = effective_->host;
            input.port = effective_->port;
            input.endpoint_known = true;
            input.transport = effective_->transport == "tcp" ? "TCP" : "UDP";
        } else if (pending_request_.host.has_value() &&
                   pending_request_.port.has_value()) {
            input.host = *pending_request_.host;
            input.port = *pending_request_.port;
            input.endpoint_known = true;
        }
        return FormatConnectionStatus(input);
    }

    // ------------------------------------------------------------------
    // 健康监控（§6.4）：由 CliApp 的 __probe__ 命令处理器与 CommandLoop 调用
    // ------------------------------------------------------------------

    /**
     * @brief 探活成功 / 用户命令成功：清零连续失败计数。
     */
    void RecordProbeSuccess() noexcept { health_policy_.OnSuccess(); }

    /**
     * @brief 探活失败：累计连续失败；达到阈值时触发异常断开处理（边沿一次）。
     * @param reason 最近一次探活的失败原因（文本并入丢失原因）。
     */
    void RecordProbeFailure(const std::string& reason) {
        if (!health_policy_.OnFailure()) return;
        TriggerLinkLoss("连续 " + std::to_string(kProbeFailureThreshold) +
                        " 次 GET_STATUS 探活失败（" + reason + "）");
    }

private:
    // ------------------------------------------------------------------
    // 内部辅助
    // ------------------------------------------------------------------

    /// @brief 输出到结果/日志面板（say 回调可为空）。
    void Say(const std::string& text) const {
        if (say_) say_(text);
    }

    /// @brief 释放 master/session 对象（调用方保证健康线程已 join）。
    void ReleaseObjects() {
        std::lock_guard lock(object_mutex_);
        master_.reset();
        session_.reset();
    }

    /// @brief 设置 master 对象（与 Cancel()/析构访问互斥）。
    void AdoptMaster(std::unique_ptr<XcpMaster> master) {
        std::lock_guard lock(object_mutex_);
        master_ = std::move(master);
    }

    /// @brief 启动健康监控线程（Connected 入口；先复位判定状态）。
    void StartHealthMonitor() {
        StopHealthMonitor();
        health_policy_ = LinkHealthPolicy{};
        health_stop_.store(false, std::memory_order_release);
        health_thread_ = std::thread([this] { HealthMonitorLoop(); });
    }

    /// @brief 置停止标志并 join 健康线程（可在健康线程之外任意时刻调用）。
    void StopHealthMonitor() {
        health_stop_.store(true, std::memory_order_release);
        if (health_thread_.joinable() &&
            health_thread_.get_id() != std::this_thread::get_id()) {
            health_thread_.join();
        }
    }

    /**
     * @brief 健康监控线程主循环：200ms 快查关闭标志 + 1s 入队一次探活。
     * @details 循环体非阻塞（sleep 最长 200ms），StopHealthMonitor 的 join 快速。
     */
    void HealthMonitorLoop() {
        auto last_probe = std::chrono::steady_clock::now();
        while (true) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(kHealthFastTickMs));
            if (health_stop_.load(std::memory_order_acquire)) break;
            if (state_.load(std::memory_order_acquire) !=
                ConnectionState::Connected) {
                break;
            }
            // 通道 1：Transport 是否已关闭（纯内存读、零总线开销）。
            if (master_ != nullptr && master_->IsTransportClosed()) {
                std::string reason = master_->TransportCloseReason();
                if (reason.empty()) reason = "传输连接已关闭";
                TriggerLinkLoss(reason);
                break;
            }
            // 通道 2：周期入队 GET_STATUS 探活（worker 串行执行）。
            const auto now = std::chrono::steady_clock::now();
            if (now - last_probe >=
                std::chrono::milliseconds(kProbeIntervalMs)) {
                last_probe = now;
                if (submit_command_) {
                    // 入队被拒（worker 忙）→ 跳过本轮、不计失败（由既有忙拒绝
                    // 规则保证：此时 worker 正在执行用户命令，其成功即活性证据）。
                    (void)submit_command_("__probe__", false);
                }
            }
        }
    }

    /**
     * @brief 异常断开处理（边沿触发）：原子迁移状态、记录原因、告警、入队清理。
     * @param reason 丢失原因文本（可来自传输关闭原因或探活阈值）。
     * @details 使用 CAS Connected→Disconnected 保证只触发一次；主动断开路径
     *          已先迁移状态，因此不会走到这里。
     */
    void TriggerLinkLoss(const std::string& reason) {
        ConnectionState expected = ConnectionState::Connected;
        if (!state_.compare_exchange_strong(expected,
                                            ConnectionState::Disconnected,
                                            std::memory_order_acq_rel)) {
            return;
        }
        {
            std::lock_guard lock(loss_mutex_);
            last_loss_reason_ = reason.empty() ? std::string("连接丢失") : reason;
        }
        health_stop_.store(true, std::memory_order_release);
        Say("[告警] 连接丢失（异常断开）：" + reason +
            "。采样已停止；按 F9 重连，采样将自动恢复。");
        if (submit_command_) {
            (void)submit_command_("__link_lost__", true);
        }
    }

    /**
     * @brief 连接流水线本体（§5）：返回 true 表示已处于 Connected 前置状态。
     */
    bool ConnectPipeline() {
        TransportSelectionRequest request;
        {
            std::lock_guard lock(data_mutex_);
            request = pending_request_;
        }
        try {
            // ---- 1. 传输层嗅探（仅未显式指定 transport 时） -----------------
            if (!request.transport_explicit) {
                if (control_cancel_.load()) {
                    Say("连接已取消。");
                    return false;
                }
                calmcar::xcp::tools::A2lEndpointSummary tcp_summary;
                calmcar::xcp::tools::A2lEndpointSummary udp_summary;
                if (const auto* sniff_info = bridge_.XcpInfo();
                    sniff_info != nullptr) {
                    tcp_summary = SummarizeA2lEndpoint(
                        *sniff_info,
                        calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp);
                    udp_summary = SummarizeA2lEndpoint(
                        *sniff_info,
                        calmcar::xcp::a2l::TransportEndpoint::Kind::UdpIp);
                    if (sniff_info->ambiguous) {
                        Say("A2L 的 IF_DATA XCP 存在歧义（多 MODULE 且未给出 "
                            "--module）：端点不作为嗅探依据。");
                    }
                }
                const auto plan = calmcar::xcp::tools::BuildDualSniffPlan(
                    tcp_summary, udp_summary, request.host, request.port,
                    calmcar::xcp::tools::SniffScope::Dual);
                if (plan.empty()) {
                    Say("没有可用于连接的端点：命令行未给出 --host/--port，"
                        "A2L 也未声明 XCP_ON_TCP_IP / XCP_ON_UDP_IP。");
                    return false;
                }
                // 判定谓词：TCP 走候选验证组件（含协议层三态），UDP 新建一条
                // 连接做 CONNECT 域内校验，判据必须一致。
                const calmcar::xcp::tools::SniffAttemptFn sniff_attempt =
                    [this](const calmcar::xcp::tools::SniffPlanEntry& entry)
                    -> calmcar::xcp::FramingVerificationResult {
                    calmcar::xcp::FramingVerificationResult verdict;
                    if (control_cancel_.load()) {
                        verdict.verdict =
                            calmcar::xcp::FramingVerdict::Inconclusive;
                        verdict.reason = "已取消";
                        return verdict;
                    }
                    const auto start = std::chrono::steady_clock::now();
                    const auto elapsed = [&start]() {
                        return static_cast<long long>(
                            std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
                    };
                    bool udp_connected = false;
                    try {
                        if (entry.transport ==
                            calmcar::xcp::TransportKind::Tcp) {
                            if (!entry.candidate.has_value()) {
                                verdict.reason = "TCP 条目缺少帧布局候选";
                                verdict.elapsed_ms = elapsed();
                                return verdict;
                            }
                            calmcar::xcp::TcpFramingProbeConfig probe;
                            probe.host = entry.host;
                            probe.port = entry.port;
                            probe.connect_timeout_ms = 3000U;
                            probe.command_timeout_ms = 1000U;
                            return calmcar::xcp::VerifyTcpFramingCandidate(
                                probe, *entry.candidate);
                        }
                        calmcar::xcp::UdpTransportConfig udp_config;
                        udp_config.remote_host = entry.host;
                        udp_config.remote_port = entry.port;
                        udp_config.packet_alignment =
                            calmcar::xcp::PacketAlignment::Bit8;
                        calmcar::xcp::XcpMasterOptions sniff_options;
                        sniff_options.timeouts.command_timeout =
                            std::chrono::milliseconds(1000);
                        sniff_options.timeouts.synch_timeout =
                            std::chrono::milliseconds(1000);
                        sniff_options.timeouts.max_retries = 0;
                        sniff_options.autodetect_version = false;
                        auto candidate_master =
                            std::make_unique<calmcar::xcp::XcpMaster>(
                                std::make_unique<
                                    calmcar::xcp::UdpTransport>(udp_config),
                                sniff_options);
                        candidate_master->Connect();
                        udp_connected = true;
                        (void)candidate_master->QueryStatus();
                        const auto session =
                            candidate_master->GetSessionParameters().connect;
                        if (session.max_cto < 8U) {
                            verdict.reason = "CONNECT 后的 MAX_CTO 小于 8";
                        } else if (session.max_dto < 8U) {
                            verdict.reason = "CONNECT 后的 MAX_DTO 小于 8";
                        } else if (session.protocol_layer_version != 1U) {
                            verdict.reason = "CONNECT 的 PL 主版本不是 1";
                        } else if (session.transport_layer_version != 1U) {
                            verdict.reason = "CONNECT 的 TL 主版本不是 1";
                        } else {
                            verdict.verdict =
                                calmcar::xcp::FramingVerdict::Accepted;
                        }
                        try {
                            candidate_master->Disconnect();
                        } catch (const std::exception&) {
                            // 故意吞掉：结论以"能否完成往返"为准
                        }
                    } catch (const calmcar::xcp::XcpException& error) {
                        verdict.verdict =
                            calmcar::xcp::ClassifyFramingFailure(
                                error.Category(), udp_connected);
                        verdict.reason = error.what();
                    } catch (const std::exception& error) {
                        verdict.verdict =
                            calmcar::xcp::FramingVerdict::Inconclusive;
                        verdict.reason = error.what();
                    }
                    verdict.elapsed_ms = elapsed();
                    return verdict;
                };
                Say("传输层嗅探：" + std::to_string(plan.size()) +
                    " 个候选依次试连，首个合法响应即采用");
                const auto sniff_result =
                    calmcar::xcp::tools::SniffTransport(plan, sniff_attempt);
                for (const auto& item : sniff_result.attempts) {
                    std::string line = "  试连 " +
                        calmcar::xcp::tools::DescribeSniffEntry(item.entry) +
                        "：" +
                        calmcar::xcp::FramingVerdictName(item.verdict) +
                        "，耗时 " + std::to_string(item.elapsed_ms) + " ms";
                    if (!item.reason.empty()) {
                        line += "，原因：" + item.reason;
                    }
                    Say(line);
                }
                if (!sniff_result.Succeeded()) {
                    if (control_cancel_.load()) {
                        Say("连接已取消。");
                    } else {
                        Say(sniff_result.FailureReport());
                    }
                    return false;
                }
                const auto& winner = *sniff_result.selected;
                request.transport = winner.transport;
                if (winner.transport == calmcar::xcp::TransportKind::Tcp) {
                    request.tcp_profile = winner.candidate->profile;
                    request.tcp_profile_auto = false;
                    request.tcp_profile_auto_legacy = false;
                    request.packet_alignment_bits =
                        static_cast<std::uint8_t>(winner.candidate->alignment);
                }
                std::string conclusion = "嗅探结论：使用 " +
                    std::string(calmcar::xcp::tools::SniffTransportName(
                        winner.transport)) +
                    " " + winner.host + ":" + std::to_string(winner.port);
                if (winner.endpoint_from_a2l) {
                    conclusion += "（端点取自 A2L）";
                }
                Say(conclusion);
            }

            // ---- 2. 汇总 A2L 传输层事实（按本次 transport 过滤后） ----------
            calmcar::xcp::A2lTransportFacts a2l_facts;
            if (const auto* xcp_info = bridge_.XcpInfo();
                xcp_info != nullptr && !xcp_info->ambiguous) {
                const auto wanted =
                    request.transport == calmcar::xcp::TransportKind::Tcp
                        ? calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp
                        : calmcar::xcp::a2l::TransportEndpoint::Kind::UdpIp;
                const auto other =
                    wanted == calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp
                        ? calmcar::xcp::a2l::TransportEndpoint::Kind::UdpIp
                        : calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp;
                calmcar::xcp::A2lAlignmentVerdict tcp_alignment_verdict;
                if (wanted ==
                    calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp) {
                    tcp_alignment_verdict.reason =
                        "A2L 快照不可信，未做原文核对";
                    if (a2l_snapshot_ != nullptr && a2l_snapshot_->trusted) {
                        const auto candidate = calmcar::xcp::ScanA2lTcpCandidate(
                            a2l_snapshot_->bytes,
                            calmcar::xcp::tools::MakeIncludeResolver(
                                {std::filesystem::path(options_.a2l_path)
                                     .parent_path(),
                                 calmcar::xcp::tools::kIncludeMaxBytes}));
                        if (!candidate.has_value()) {
                            tcp_alignment_verdict.reason =
                                "A2L 原文不在受限子集内，无法证明 alignment "
                                "声明位置";
                        } else {
                            std::vector<calmcar::xcp::SdkTcpEndpointFacts>
                                facts;
                            std::vector<bool> plus_flags;
                            for (const auto& endpoint : xcp_info->transports) {
                                if (endpoint.kind != wanted) continue;
                                calmcar::xcp::SdkTcpEndpointFacts fact;
                                fact.host = endpoint.remote_host;
                                fact.port = endpoint.remote_port;
                                fact.version = endpoint.version;
                                fact.alignment_declared =
                                    endpoint.packet_alignment_declared;
                                if (endpoint.packet_alignment_declared)
                                    fact.alignment = endpoint.packet_alignment;
                                facts.push_back(std::move(fact));
                                plus_flags.push_back(xcp_info->from_xcp_plus);
                            }
                            tcp_alignment_verdict =
                                calmcar::xcp::CrossCheckA2lTcpAlignment(
                                    *candidate, facts, plus_flags);
                        }
                    }
                }
                for (const auto& endpoint : xcp_info->transports) {
                    if (endpoint.kind == other) {
                        a2l_facts.other_kind_declared = true;
                        continue;
                    }
                    if (endpoint.kind != wanted) continue;
                    ++a2l_facts.instance_count;
                    const bool alignment_usable =
                        wanted !=
                                calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp
                            ? endpoint.packet_alignment_declared
                            : (tcp_alignment_verdict.trust ==
                                   calmcar::xcp::A2lAlignmentTrust::kTrusted &&
                               tcp_alignment_verdict.bits.has_value() &&
                               endpoint.packet_alignment_declared &&
                               endpoint.packet_alignment ==
                                   *tcp_alignment_verdict.bits);
                    if (wanted ==
                            calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp &&
                        !alignment_usable) {
                        a2l_facts.instance_alignment_unverified = true;
                    }
                    a2l_facts.instances.push_back(
                        calmcar::xcp::A2lEndpointInstance{
                            endpoint.remote_host, endpoint.remote_port,
                            alignment_usable ? endpoint.packet_alignment
                                             : static_cast<std::uint8_t>(0U),
                            endpoint.version});
                    if (!alignment_usable &&
                        endpoint.packet_alignment_declared &&
                        wanted ==
                            calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp) {
                        Say("A2L TCP alignment 解析结果 " +
                            std::to_string(static_cast<unsigned>(
                                endpoint.packet_alignment)) +
                            " bit 未通过原文核对（" +
                            tcp_alignment_verdict.reason +
                            "），不作为连接依据；如需 V1.5 请显式指定 "
                            "--packet-alignment。");
                    }
                    if (a2l_facts.declared) continue;  // 标量字段：先到先得
                    a2l_facts.declared = true;
                    a2l_facts.port = endpoint.remote_port;
                    a2l_facts.host = endpoint.remote_host;
                    if (alignment_usable && endpoint.packet_alignment != 0U) {
                        a2l_facts.packet_alignment_bits =
                            endpoint.packet_alignment;
                        a2l_facts.alignment_declared = true;
                    }
                    if (endpoint.version != 0U) {
                        a2l_facts.transport_version =
                            calmcar::xcp::XcpProtocolVersion{
                                static_cast<std::uint8_t>(
                                    endpoint.version >> 8U),
                                static_cast<std::uint8_t>(
                                    endpoint.version & 0xFFU)};
                    }
                    if (wanted ==
                        calmcar::xcp::a2l::TransportEndpoint::Kind::TcpIp) {
                        a2l_facts.profile_hint = "XCP_ON_TCP_IP(TL ";
                        if (endpoint.version != 0U) {
                            a2l_facts.profile_hint +=
                                calmcar::xcp::XcpProtocolVersion{
                                    static_cast<std::uint8_t>(
                                        endpoint.version >> 8U),
                                    static_cast<std::uint8_t>(
                                        endpoint.version & 0xFFU)}
                                    .ToString();
                        } else {
                            a2l_facts.profile_hint += "未声明";
                        }
                        a2l_facts.profile_hint += ")";
                    }
                }
                if (xcp_info->protocol_layer.version != 0U) {
                    a2l_facts.protocol_version =
                        calmcar::xcp::XcpProtocolVersion{
                            static_cast<std::uint8_t>(
                                xcp_info->protocol_layer.version >> 8U),
                            static_cast<std::uint8_t>(
                                xcp_info->protocol_layer.version & 0xFFU)};
                }
            }

            if (calmcar::xcp::DiscardUnmatchedTcpEndpointEvidence(request,
                                                                  a2l_facts)) {
                Say("显式 TCP 端点无法与唯一 A2L 端点确认一致；"
                    "不使用该 A2L 端点的传输层版本和对齐证据。");
            }
            std::string selection_error;
            auto selection = calmcar::xcp::ResolveTransportSelection(
                request, a2l_facts, &selection_error);
            if (!selection.has_value()) {
                Say("传输层配置错误: " + selection_error);
                return false;
            }
            Say(calmcar::xcp::tools::FormatSelectionSummary(*selection));
            for (const auto& note : selection->notes) {
                Say("  · " + note);
            }

            if (control_cancel_.load()) {
                Say("连接已取消。");
                return false;
            }

            // ---- 3. 构造会话与 master 选项 ---------------------------------
            auto session = std::make_unique<calmcar::xcp::MeasurementSession>(
                event_bound_database_);
            calmcar::xcp::XcpMasterOptions master_options;
            master_options.event_listener = session.get();
            master_options.version_policy.protocol_version =
                selection->protocol_version;
            master_options.version_policy.transport_version =
                selection->transport_version;
            master_options.version_policy.a2l_protocol_version =
                a2l_facts.protocol_version;
            master_options.version_policy.a2l_transport_version =
                a2l_facts.transport_version;

            bool master_connected = false;

            // ---- 4. TCP auto / auto-legacy 协商 ---------------------------
            if (selection->transport == calmcar::xcp::TransportKind::Tcp &&
                selection->wire_profile_auto) {
                const bool strict_auto =
                    selection->wire_profile_source ==
                    calmcar::xcp::WireProfileSource::Auto;
                if (!strict_auto) {
                    Say("警告: auto-legacy 采用首个相容候选，并非唯一识别；"
                        "多次试连可能影响 ECU 会话。");
                }

                std::vector<calmcar::xcp::TcpFramingCandidate> candidates;
                if (strict_auto) {
                    calmcar::xcp::TcpFramingCandidateRequest evidence;
                    if (a2l_facts.transport_version.has_value()) {
                        evidence.transport_layer_version =
                            static_cast<std::uint16_t>(
                                (static_cast<std::uint16_t>(
                                     a2l_facts.transport_version->major)
                                 << 8U) |
                                a2l_facts.transport_version->minor);
                    }
                    if (a2l_facts.alignment_declared) {
                        switch (a2l_facts.packet_alignment_bits) {
                            case 8U:
                                evidence.alignment =
                                    calmcar::xcp::PacketAlignment::Bit8;
                                break;
                            case 16U:
                                evidence.alignment =
                                    calmcar::xcp::PacketAlignment::Bit16;
                                break;
                            case 32U:
                                evidence.alignment =
                                    calmcar::xcp::PacketAlignment::Bit32;
                                break;
                            default:
                                evidence.alignment =
                                    calmcar::xcp::PacketAlignment::Unknown;
                                break;
                        }
                    }
                    candidates =
                        calmcar::xcp::BuildTcpFramingCandidates(evidence);
                } else {
                    candidates = calmcar::xcp::DefaultFramingCandidates();
                }

                calmcar::xcp::FramingAttemptFn attempt;
                if (strict_auto) {
                    calmcar::xcp::TcpFramingProbeConfig probe;
                    probe.host = selection->host;
                    probe.port = selection->port;
                    probe.connect_timeout_ms = 3000U;
                    probe.command_timeout_ms = 1000U;
                    attempt = [this, probe](const calmcar::xcp::TcpFramingCandidate&
                                                candidate)
                        -> calmcar::xcp::FramingVerificationResult {
                        if (control_cancel_.load()) {
                            calmcar::xcp::FramingVerificationResult verdict;
                            verdict.verdict =
                                calmcar::xcp::FramingVerdict::Inconclusive;
                            verdict.reason = "已取消";
                            return verdict;
                        }
                        return calmcar::xcp::VerifyTcpFramingCandidate(
                            probe, candidate);
                    };
                } else {
                    attempt = [this, &selection, &master_options,
                               &master_connected](
                                  const calmcar::xcp::TcpFramingCandidate&
                                      candidate)
                        -> calmcar::xcp::FramingVerificationResult {
                        calmcar::xcp::FramingVerificationResult verdict;
                        if (control_cancel_.load()) {
                            verdict.verdict =
                                calmcar::xcp::FramingVerdict::Inconclusive;
                            verdict.reason = "已取消";
                            return verdict;
                        }
                        calmcar::xcp::TcpTransportConfig tcp_config;
                        tcp_config.role = calmcar::xcp::TcpRole::Master;
                        tcp_config.remote_host = selection->host;
                        tcp_config.remote_port = selection->port;
                        tcp_config.packet_alignment = candidate.alignment;
                        tcp_config.wire_profile = candidate.profile;
                        auto candidate_master =
                            std::make_unique<calmcar::xcp::XcpMaster>(
                                std::make_unique<calmcar::xcp::TcpTransport>(
                                    tcp_config),
                                master_options);
                        try {
                            candidate_master->Connect();
                            const auto session =
                                candidate_master->GetSessionParameters()
                                    .connect;
                            if (session.max_cto < 8U) {
                                verdict.reason = "CONNECT 后的 MAX_CTO 小于 8";
                                return verdict;
                            }
                            if (session.max_dto < 8U) {
                                verdict.reason = "CONNECT 后的 MAX_DTO 小于 8";
                                return verdict;
                            }
                            if (session.protocol_layer_version != 1U) {
                                verdict.reason = "CONNECT 的 PL 主版本不是 1";
                                return verdict;
                            }
                            if (session.transport_layer_version != 1U) {
                                verdict.reason = "CONNECT 的 TL 主版本不是 1";
                                return verdict;
                            }
                        } catch (const std::exception& error) {
                            verdict.reason = error.what();
                            return verdict;
                        }
                        verdict.verdict =
                            calmcar::xcp::FramingVerdict::Accepted;
                        // auto-legacy：首个 Accepted 的 candidate 保留为正式
                        // master（已 Connect）；严格 auto 路径不会走到这里。
                        AdoptMaster(std::move(candidate_master));
                        master_connected = true;
                        return verdict;
                    };
                }

                const auto outcome =
                    calmcar::xcp::NegotiateTcpFraming(candidates, attempt);
                for (const auto& item : outcome.attempts) {
                    std::string line = "  试连 " +
                        std::string(calmcar::xcp::FramingCandidateName(
                            item.candidate)) +
                        "：" +
                        std::string(calmcar::xcp::FramingVerdictName(item.verdict)) +
                        "，耗时 " + std::to_string(item.elapsed_ms) + " ms";
                    if (!item.failure_reason.empty()) {
                        line += "，原因：" + item.failure_reason;
                    }
                    Say(line);
                }
                if (!outcome.selected.has_value()) {
                    if (control_cancel_.load()) {
                        Say("连接已取消。");
                        return false;
                    }
                    Say(outcome.Summary());
                    if (calmcar::xcp::tools::TcpNegotiationExitCode(outcome) ==
                        calmcar::xcp::tools::kAutoNegotiationInconclusive) {
                        Say("存在未决候选：对端没有给出可判读的协议层回应，无法"
                            "据此排除布局。请依次核查：地址与端口是否正确、对端"
                            "是否在运行、对端是否已启用 XCP；若 TCP 能建立连接"
                            "但仍无应答，通常是帧布局（wire profile 或 "
                            "PACKET_ALIGNMENT）不匹配。");
                    } else {
                        Say("全部候选都被对端拒绝：请核对对端实际使用的帧布局与 "
                            "PACKET_ALIGNMENT。");
                    }
                    return false;
                }
                Say(std::string(strict_auto ? "验证通过的布局："
                                            : "首个相容配置：") +
                    std::string(
                        calmcar::xcp::FramingCandidateName(*outcome.selected)) +
                    "；" +
                    (strict_auto
                         ? "已用全新连接确认，正式会话将另建连接。"
                         : "其他候选未被排除。"));
                request.packet_alignment_bits =
                    static_cast<std::uint8_t>(outcome.selected->alignment);
                selection->wire_profile = outcome.selected->profile;
                selection->alignment = outcome.selected->alignment;
                selection->alignment_source =
                    calmcar::xcp::AlignmentSource::ProfileDefault;

                if (control_cancel_.load()) {
                    Say("连接已取消。");
                    return false;
                }
                if (strict_auto) {
                    // 正式会话另建连接：试连连接已由验证组件关闭，绝不复用。
                    calmcar::xcp::TcpTransportConfig tcp_config;
                    tcp_config.role = calmcar::xcp::TcpRole::Master;
                    tcp_config.remote_host = selection->host;
                    tcp_config.remote_port = selection->port;
                    tcp_config.packet_alignment = outcome.selected->alignment;
                    tcp_config.wire_profile = outcome.selected->profile;
                    AdoptMaster(std::make_unique<calmcar::xcp::XcpMaster>(
                        std::make_unique<calmcar::xcp::TcpTransport>(
                            tcp_config),
                        master_options));
                    master_->Connect();
                    master_connected = true;
                }
            } else if (selection->transport ==
                       calmcar::xcp::TransportKind::Tcp) {
                calmcar::xcp::TcpTransportConfig tcp_config;
                tcp_config.role = calmcar::xcp::TcpRole::Master;
                tcp_config.remote_host = selection->host;
                tcp_config.remote_port = selection->port;
                tcp_config.packet_alignment = selection->alignment;
                tcp_config.wire_profile = selection->wire_profile;
                AdoptMaster(std::make_unique<calmcar::xcp::XcpMaster>(
                    std::make_unique<calmcar::xcp::TcpTransport>(tcp_config),
                    master_options));
            } else {
                calmcar::xcp::UdpTransportConfig udp_config;
                udp_config.remote_host = selection->host;
                udp_config.remote_port = selection->port;
                udp_config.packet_alignment = selection->alignment;
                AdoptMaster(std::make_unique<calmcar::xcp::XcpMaster>(
                    std::make_unique<calmcar::xcp::UdpTransport>(udp_config),
                    master_options));
            }
            // 非 auto 路径（以及严格 auto 之外的显式配置）在此建立正式连接。
            if (!master_connected) {
                if (control_cancel_.load()) {
                    Say("连接已取消。");
                    return false;
                }
                master_->Connect();
            }
            if (control_cancel_.load()) {
                Say("连接已取消。");
                return false;
            }

            session->Bind(*master_);
            AdoptSession(std::move(session));

            // ---- 5. 版本取证 + effective 快照 ----------------------------
            {
                const auto pl = master_->GetProtocolVersionSnapshot();
                const auto tl = master_->GetTransportVersionSnapshot();
                const auto authoritative = [](const auto& evidence) {
                    return evidence.source !=
                               calmcar::xcp::VersionSource::Unknown &&
                           evidence.confidence !=
                               calmcar::xcp::VersionConfidence::Unknown;
                };
                const std::optional<calmcar::xcp::XcpProtocolVersion>
                    pl_effective =
                        authoritative(pl.evidence)
                            ? std::optional<
                                  calmcar::xcp::XcpProtocolVersion>(
                                  pl.effective)
                            : std::nullopt;
                const std::optional<calmcar::xcp::XcpProtocolVersion>
                    tl_effective =
                        authoritative(tl.evidence)
                            ? std::optional<
                                  calmcar::xcp::XcpProtocolVersion>(
                                  tl.effective)
                            : std::nullopt;
                calmcar::xcp::tools::EffectiveConnection effective =
                    calmcar::xcp::tools::MakeEffectiveConnection(
                        *selection, pl_effective, tl_effective);
                if (!options_.a2l_snapshot_root.empty()) {
                    effective.a2l_snapshot_root =
                        options_.a2l_snapshot_root;
                }
                if (request.preset_xcplite) {
                    effective.preset_xcplite = true;
                }
                {
                    std::lock_guard lock(data_mutex_);
                    effective_ = std::move(effective);
                }
                calmcar::xcp::tools::RuntimeVersionStatus version_status;
                version_status.pl_reported = pl.evidence.reported;
                version_status.pl_effective = pl.effective;
                version_status.tl_reported = tl.evidence.reported;
                version_status.tl_effective = tl.effective;
                version_status.pl_conservative = pl.conservative;
                version_status.tl_conservative = tl.conservative;
                version_status.get_version_outcome =
                    pl.evidence.source ==
                            calmcar::xcp::VersionSource::GetVersion
                        ? "可用"
                        : "不可用（按显式/A2L 证据解析）";
                Say(calmcar::xcp::tools::FormatRuntimeVersionSummary(
                    version_status));
                for (const auto& conflict : master_->VersionConflicts()) {
                    Say("  · 版本证据冲突: " + conflict);
                }
            }
            Say(std::string("XCP on ") +
                (selection->transport == calmcar::xcp::TransportKind::Tcp
                     ? "TCP"
                     : "UDP") +
                " 已连接: " + selection->host + ":" +
                std::to_string(selection->port));
            return true;
        } catch (const std::exception& error) {
            Say(std::string("XCP 连接/运行失败: ") + error.what());
            return false;
        } catch (...) {
            Say("XCP 连接/运行失败: 未知异常");
            return false;
        }
    }

private:
    /**
     * @brief 接管 session 对象的所有权（在 Bind 之后调用）。
     * @param session 已绑定到 master_ 的测量会话。
     */
    void AdoptSession(std::unique_ptr<MeasurementSession> session) {
        std::lock_guard lock(object_mutex_);
        session_ = std::move(session);
    }

    /// @brief CLI/工程配置合并后的只读选项快照。
    const Options& options_;
    /// @brief 已绑定 DAQ 事件候选的测量数据库。
    calmcar::xcp::IMeasurementDatabase& event_bound_database_;
    /// @brief A2L 桥接对象（寿命覆盖本控制器）。
    const calmcar::xcp::a2l::A2lBridge& bridge_;
    /// @brief 受控 A2L 快照（可为空）。
    const calmcar::xcp::TrustedA2lSnapshot* a2l_snapshot_;
    /// @brief 输出到结果/日志面板的回调。
    std::function<void(const std::string&)> say_;
    /// @brief UI 置位的取消标志。
    const std::atomic<bool>& control_cancel_;
    /// @brief 内部命令入队桥。
    std::function<bool(const std::string&, bool)> submit_command_;

    /// @brief 连接状态（原子读）。
    std::atomic<ConnectionState> state_{ConnectionState::Disconnected};
    /// @brief 当前测量会话对象（统一重建模型）。
    std::unique_ptr<MeasurementSession> session_;
    /// @brief 当前 XCP master 对象（统一重建模型）。
    std::unique_ptr<XcpMaster> master_;
    /// @brief 保护 session_/master_ 的发布与释放（与 Cancel 互斥）。
    std::mutex object_mutex_;
    /// @brief 保护 pending_request_ 与 effective_。
    mutable std::mutex data_mutex_;
    /// @brief 待生效的传输层请求。
    TransportSelectionRequest pending_request_;
    /// @brief 最近一次成功连接快照。
    std::optional<EffectiveConnection> effective_;
    /// @brief 健康监控线程。
    std::thread health_thread_;
    /// @brief 健康监控线程停止标志。
    std::atomic<bool> health_stop_{false};
    /// @brief 链路健康判定（仅 worker 线程访问）。
    LinkHealthPolicy health_policy_;
    /// @brief 保护 last_loss_reason_。
    mutable std::mutex loss_mutex_;
    /// @brief 最近一次异常断开原因。
    std::string last_loss_reason_;
};

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_XCP_MASTER_CONNECTION_CONTROLLER_HPP_
