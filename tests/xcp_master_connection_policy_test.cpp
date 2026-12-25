// ============================================================================
// xcp_master_connection_policy_test.cpp —— 连接生命周期纯逻辑单测
//
// 覆盖方案 §12.1：
//   - endpoint 命令参数解析 / 校验（成对、空 host、port 范围、非数字、溢出）
//   - 连接状态栏文案（四状态 × 端点已知/待嗅探/异常断开）
//   - save 的 connection 来源规则（effective 有/无）
//   - 链路健康判定 LinkHealthPolicy（阈值 2、边沿触发一次、成功清零、
//     入队被拒不计失败）
// ============================================================================

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "tools/xcp_master/connection_policy.hpp"

namespace {

using calmcar::xcp::tools::ChooseConnectionSource;
using calmcar::xcp::tools::ConnectionSource;
using calmcar::xcp::tools::ConnectionState;
using calmcar::xcp::tools::ConnectionStatusInput;
using calmcar::xcp::tools::EndpointArguments;
using calmcar::xcp::tools::EndpointFingerprint;
using calmcar::xcp::tools::FormatConnectionStatus;
using calmcar::xcp::tools::kProbeFailureThreshold;
using calmcar::xcp::tools::LinkHealthPolicy;
using calmcar::xcp::tools::ParseEndpointArguments;
using calmcar::xcp::tools::ShouldAutoResumeOnEndpoint;

/** @brief 便捷构造 endpoint 参数列表。 */
std::vector<std::string> Args(std::initializer_list<std::string> values) {
    return std::vector<std::string>(values);
}

TEST(XcpMasterConnectionPolicyTest, ParsesValidEndpointArguments) {
    const auto parsed = ParseEndpointArguments(Args({"127.0.0.1", "5555"}));
    ASSERT_TRUE(parsed.ok);
    EXPECT_EQ(parsed.host, "127.0.0.1");
    EXPECT_EQ(parsed.port, 5555U);
    EXPECT_TRUE(parsed.error.empty());
}

TEST(XcpMasterConnectionPolicyTest, RejectsMissingEndpointArguments) {
    const auto empty = ParseEndpointArguments(Args({}));
    EXPECT_FALSE(empty.ok);
    EXPECT_FALSE(empty.error.empty());
    const auto single = ParseEndpointArguments(Args({"127.0.0.1"}));
    EXPECT_FALSE(single.ok);
    EXPECT_NE(single.error.find("成对"), std::string::npos);
}

TEST(XcpMasterConnectionPolicyTest, RejectsTooManyEndpointArguments) {
    const auto parsed =
        ParseEndpointArguments(Args({"127.0.0.1", "5555", "extra"}));
    EXPECT_FALSE(parsed.ok);
    EXPECT_FALSE(parsed.error.empty());
}

TEST(XcpMasterConnectionPolicyTest, RejectsInvalidHostAndPort) {
    const auto empty_host = ParseEndpointArguments(Args({"", "5555"}));
    EXPECT_FALSE(empty_host.ok);
    EXPECT_NE(empty_host.error.find("host"), std::string::npos);

    for (const auto& port :
         std::vector<std::string>{"0", "65536", "abc", "12a", "99999999999999",
                                  ""}) {
        const auto parsed = ParseEndpointArguments(Args({"127.0.0.1", port}));
        EXPECT_FALSE(parsed.ok) << "port=" << port;
        EXPECT_FALSE(parsed.error.empty());
    }
    const auto max_port = ParseEndpointArguments(Args({"127.0.0.1", "65535"}));
    EXPECT_TRUE(max_port.ok);
    EXPECT_EQ(max_port.port, 65535U);
}

TEST(XcpMasterConnectionPolicyTest, FormatsDisconnectedStatus) {
    ConnectionStatusInput input;
    input.state = ConnectionState::Disconnected;
    EXPECT_NE(FormatConnectionStatus(input).find("待嗅探"), std::string::npos);

    input.host = "10.0.0.2";
    input.port = 5555;
    input.endpoint_known = true;
    const auto known = FormatConnectionStatus(input);
    EXPECT_NE(known.find("未连接"), std::string::npos);
    EXPECT_NE(known.find("10.0.0.2:5555"), std::string::npos);

    input.loss_reason = "对端已关闭连接（EOF）";
    const auto lost = FormatConnectionStatus(input);
    EXPECT_NE(lost.find("连接丢失"), std::string::npos);
    EXPECT_NE(lost.find("对端已关闭连接（EOF）"), std::string::npos);
    EXPECT_NE(lost.find("F9"), std::string::npos);
}

TEST(XcpMasterConnectionPolicyTest, FormatsTransientAndConnectedStatus) {
    ConnectionStatusInput input;
    input.state = ConnectionState::Connecting;
    EXPECT_EQ(FormatConnectionStatus(input), "连接中…");
    input.state = ConnectionState::Disconnecting;
    EXPECT_EQ(FormatConnectionStatus(input), "断开中…");

    input.state = ConnectionState::Connected;
    input.host = "127.0.0.1";
    input.port = 5557;
    input.endpoint_known = true;
    input.transport = "TCP";
    const auto connected = FormatConnectionStatus(input);
    EXPECT_NE(connected.find("已连接"), std::string::npos);
    EXPECT_NE(connected.find("127.0.0.1:5557"), std::string::npos);
    EXPECT_NE(connected.find("TCP"), std::string::npos);
}

TEST(XcpMasterConnectionPolicyTest, ChoosesConnectionSourceByEffective) {
    EXPECT_EQ(ChooseConnectionSource(true), ConnectionSource::Effective);
    EXPECT_EQ(ChooseConnectionSource(false), ConnectionSource::Request);
}

TEST(XcpMasterConnectionPolicyTest, HealthPolicyTriggersOnceAtThreshold) {
    EXPECT_EQ(kProbeFailureThreshold, 2);
    LinkHealthPolicy policy;
    EXPECT_FALSE(policy.OnFailure());
    EXPECT_EQ(policy.ConsecutiveFailures(), 1);
    EXPECT_FALSE(policy.Lost());
    EXPECT_TRUE(policy.OnFailure());
    EXPECT_TRUE(policy.Lost());
    // 已锁存后再次失败不再触发边沿（只告警一次）。
    EXPECT_FALSE(policy.OnFailure());
}

TEST(XcpMasterConnectionPolicyTest, HealthPolicyResetsOnSuccess) {
    LinkHealthPolicy policy;
    EXPECT_FALSE(policy.OnFailure());
    policy.OnSuccess();
    EXPECT_EQ(policy.ConsecutiveFailures(), 0);
    EXPECT_FALSE(policy.OnFailure());
    EXPECT_TRUE(policy.OnFailure());
    policy.OnSuccess();
    EXPECT_FALSE(policy.Lost());
    EXPECT_EQ(policy.ConsecutiveFailures(), 0);
}

TEST(XcpMasterConnectionPolicyTest, HealthPolicySkipDoesNotCountFailure) {
    LinkHealthPolicy policy;
    EXPECT_FALSE(policy.OnFailure());
    policy.OnSkipped();
    EXPECT_EQ(policy.ConsecutiveFailures(), 1);
    EXPECT_FALSE(policy.Lost());
    EXPECT_TRUE(policy.OnFailure());
}

// ---------------------------------------------------------------------------
// B2：自动恢复采样的端点一致性判定 ShouldAutoResumeOnEndpoint
// ---------------------------------------------------------------------------

/** @brief 便捷构造端点指纹。 */
EndpointFingerprint Fingerprint(std::string host, std::uint16_t port,
                                std::string transport) {
    EndpointFingerprint fingerprint;
    fingerprint.host = std::move(host);
    fingerprint.port = port;
    fingerprint.transport = std::move(transport);
    return fingerprint;
}

TEST(XcpMasterAutoResumeEndpointTest, SameEndpointAllowsAutoResume) {
    const auto recorded = Fingerprint("127.0.0.1", 5555, "tcp");
    const auto current = Fingerprint("127.0.0.1", 5555, "tcp");
    EXPECT_TRUE(ShouldAutoResumeOnEndpoint(recorded, current));
}

TEST(XcpMasterAutoResumeEndpointTest, DifferentHostBlocksAutoResume) {
    const auto recorded = Fingerprint("127.0.0.1", 5555, "tcp");
    const auto current = Fingerprint("192.168.1.10", 5555, "tcp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(recorded, current));
}

TEST(XcpMasterAutoResumeEndpointTest, DifferentPortBlocksAutoResume) {
    const auto recorded = Fingerprint("127.0.0.1", 5555, "tcp");
    const auto current = Fingerprint("127.0.0.1", 5556, "tcp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(recorded, current));
}

TEST(XcpMasterAutoResumeEndpointTest, DifferentTransportBlocksAutoResume) {
    const auto recorded = Fingerprint("127.0.0.1", 5555, "tcp");
    const auto current = Fingerprint("127.0.0.1", 5555, "udp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(recorded, current));
}

TEST(XcpMasterAutoResumeEndpointTest, MissingRecordedBlocksAutoResume) {
    const auto current = Fingerprint("127.0.0.1", 5555, "tcp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(std::nullopt, current));
}

TEST(XcpMasterAutoResumeEndpointTest, MissingCurrentBlocksAutoResume) {
    const auto recorded = Fingerprint("127.0.0.1", 5555, "tcp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(recorded, std::nullopt));
}

TEST(XcpMasterAutoResumeEndpointTest, BothMissingBlocksAutoResume) {
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(std::nullopt, std::nullopt));
}

TEST(XcpMasterAutoResumeEndpointTest, A2lEmptyHostSameEndpointAllowsAutoResume) {
    // TCP 端点来自 A2L 时 host 可为空、port 可为 0；两侧一致仍应允许恢复。
    const auto recorded = Fingerprint("", 0, "tcp");
    const auto current = Fingerprint("", 0, "tcp");
    EXPECT_TRUE(ShouldAutoResumeOnEndpoint(recorded, current));
}

TEST(XcpMasterAutoResumeEndpointTest, EmptyHostVsKnownHostBlocksAutoResume) {
    // 一侧端点已知、另一侧来自 A2L 为空：视为不一致，保守不恢复。
    const auto recorded = Fingerprint("", 0, "tcp");
    const auto current = Fingerprint("127.0.0.1", 5555, "tcp");
    EXPECT_FALSE(ShouldAutoResumeOnEndpoint(recorded, current));
}

}  // namespace
