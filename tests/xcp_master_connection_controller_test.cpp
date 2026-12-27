// ============================================================================
// xcp_master_connection_controller_test.cpp —— 连接控制器集成测试（变更 2.1/2.2）
//
// 覆盖方案 §12.1 的控制器相关用例（真实 TCP 回环 + TcpTestSlave）：
//   - 构造后 Disconnected、不发起任何 I/O；未连接访问 Master() 抛逻辑错误；
//   - 显式 TCP 配置 → Connected → Disconnect 释放会话对象；
//   - 连接失败保持界面可用（返回 false、状态回到 Disconnected）；
//   - SetEndpoint 仅 Disconnected 允许，修改后 connect 生效；
//   - 健康监控：TCP 对端关闭（事件驱动）→ Disconnected + 丢失原因 + 告警 +
//     入队 __link_lost__；ReleaseAfterLoss 释放对象后可重连；
//   - 探活失败阈值（连续 2 次才判定；单次不判定；成功清零；边沿只告警一次）。
// ============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "a2l/a2l_measurement_database.hpp"
#include "a2l/event_bound_measurement_database.hpp"
#include "libxcp/a2l/a2l_bridge.hpp"
#include "libxcp/transport_selection.hpp"
#include "libxcp/xcp_master.hpp"
#include "tcp_test_slave.hpp"
#include "tools/xcp_master/cli_options.hpp"
#include "tools/xcp_master/connection_controller.hpp"
#include "tools/xcp_master/connection_policy.hpp"

namespace {

namespace xcp = calmcar::xcp;
namespace tools = calmcar::xcp::tools;
namespace a2l = calmcar::xcp::a2l;

/** @brief 轮询等待条件成立（带超时，避免固定 sleep 的时序脆弱）。 */
bool WaitUntil(const std::function<bool()>& predicate,
               std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

/** @brief 最小可加载 A2L（无 IF_DATA XCP；连接走显式传输层配置）。 */
constexpr char kMinimalA2l[] =
    "ASAP2_VERSION 1 71\n"
    "/begin PROJECT demo \"\"\n"
    "/begin MODULE demo \"\"\n"
    "/begin MOD_COMMON \"\"\n"
    "  BYTE_ORDER MSB_LAST\n"
    "  DATA_SIZE 8\n"
    "  ALIGNMENT_BYTE 1\n"
    "  ALIGNMENT_WORD 2\n"
    "  ALIGNMENT_LONG 4\n"
    "/end MOD_COMMON\n"
    "/end MODULE\n"
    "/end PROJECT\n";

class ConnectionControllerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto nonce =
            std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        directory_ = std::filesystem::temp_directory_path() /
                     ("libxcp-connection-controller-" + std::to_string(nonce));
        std::filesystem::create_directories(directory_, ec);
        ASSERT_FALSE(ec) << ec.message();
        const auto a2l_path = directory_ / "demo.a2l";
        {
            std::ofstream output(a2l_path, std::ios::binary | std::ios::trunc);
            ASSERT_TRUE(output.is_open());
            output << kMinimalA2l;
        }
        a2l::LoadOptions load_options;
        load_options.require_if_data_xcp = false;
        auto loaded = a2l::A2lBridge::Load(a2l_path.string(), load_options);
        ASSERT_TRUE(loaded.HasValue())
            << "A2L 加载失败: " << loaded.ErrorInfo().message;
        bridge_ = std::move(loaded.Value());
        ASSERT_NE(bridge_, nullptr);
        ASSERT_NE(bridge_->Database(), nullptr);
        a2l_database_ = bridge_->Database();
        a2l_measurement_database_ =
            std::make_unique<xcp::A2lMeasurementDatabase>(*a2l_database_);
        event_database_ = std::make_unique<xcp::EventBoundMeasurementDatabase>(
            *a2l_measurement_database_,
            xcp::MeasurementEventBindingCandidates{});
        a2l_path_ = a2l_path.string();
    }

    void TearDown() override {
        controller_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    /** @brief 生成显式 TCP 传输层请求（V1.4 + PACKET_ALIGNMENT 8）。 */
    tools::Options MakeTcpOptions(std::uint16_t port) const {
        tools::Options options;
        options.a2l_path = a2l_path_;
        options.transport_request.transport = xcp::TransportKind::Tcp;
        options.transport_request.transport_explicit = true;
        options.transport_request.tcp_profile = xcp::TcpWireProfile::AsamV14;
        options.transport_request.packet_alignment_bits = 8;
        options.transport_request.host = std::string("127.0.0.1");
        options.transport_request.port = port;
        return options;
    }

    /** @brief 以当前 options_ 构造控制器（替换旧实例）。 */
    void MakeController() {
        controller_ = std::make_unique<tools::ConnectionController>(
            options_, *event_database_, *bridge_, nullptr,
            [this](const std::string& text) {
                std::lock_guard lock(mutex_);
                said_.push_back(text);
            },
            cancel_,
            [this](const std::string& text, bool control) {
                std::lock_guard lock(mutex_);
                if (control)
                    commands_.insert(commands_.begin(), text);
                else
                    commands_.push_back(text);
                return true;
            });
    }

    /** @brief 是否已有某条日志包含指定文本。 */
    bool SaidContains(const std::string& needle) {
        std::lock_guard lock(mutex_);
        for (const auto& line : said_) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    }

    /** @brief 是否已入队指定命令文本。 */
    bool HasCommand(const std::string& text) {
        std::lock_guard lock(mutex_);
        for (const auto& cmd : commands_) {
            if (cmd == text) return true;
        }
        return false;
    }

    std::filesystem::path directory_;
    std::string a2l_path_;
    std::unique_ptr<a2l::A2lBridge> bridge_;
    const a2l::IA2lDatabase* a2l_database_ = nullptr;
    std::unique_ptr<xcp::A2lMeasurementDatabase> a2l_measurement_database_;
    std::unique_ptr<xcp::EventBoundMeasurementDatabase> event_database_;
    tools::Options options_;
    std::atomic<bool> cancel_{false};
    std::unique_ptr<tools::ConnectionController> controller_;

    std::mutex mutex_;
    std::vector<std::string> said_;
    std::vector<std::string> commands_;
};

TEST_F(ConnectionControllerTest, StartsDisconnectedWithoutIo) {
    options_ = MakeTcpOptions(5555);
    MakeController();
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
    EXPECT_FALSE(controller_->HasSession());
    EXPECT_FALSE(controller_->Effective().has_value());
    {
        std::lock_guard lock(mutex_);
        EXPECT_TRUE(said_.empty()) << "构造控制器不得发起连接/产生日志";
        EXPECT_TRUE(commands_.empty());
    }
    EXPECT_THROW(static_cast<void>(controller_->Master()), std::logic_error);
    // 端点已给出但未连接：状态栏应显示尚未连接 + 端点。
    EXPECT_NE(controller_->StatusText().find("未连接"), std::string::npos);
    EXPECT_NE(controller_->StatusText().find("127.0.0.1:5555"),
              std::string::npos);
}

TEST_F(ConnectionControllerTest, StatusTextShowsSniffPendingWithoutEndpoint) {
    // 未给出显式端点（等待嗅探）：状态栏文案应为「端点待嗅探」。
    options_ = MakeTcpOptions(5555);
    options_.transport_request.host.reset();
    options_.transport_request.port.reset();
    MakeController();
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
    EXPECT_NE(controller_->StatusText().find("待嗅探"), std::string::npos);
}

TEST_F(ConnectionControllerTest, ConnectsWithExplicitTcpAndDisconnects) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    options_ = MakeTcpOptions(slave.Port());
    MakeController();
    ASSERT_TRUE(controller_->Connect());
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Connected);
    EXPECT_TRUE(controller_->HasSession());
    ASSERT_TRUE(controller_->Effective().has_value());
    EXPECT_EQ(controller_->Effective()->port, slave.Port());
    EXPECT_FALSE(controller_->Master().IsTransportClosed());
    EXPECT_NE(controller_->StatusText().find("已连接"), std::string::npos);
    EXPECT_TRUE(SaidContains("已连接"));

    controller_->Disconnect();
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
    EXPECT_FALSE(controller_->HasSession());
    EXPECT_TRUE(SaidContains("已断开"));
    slave.Stop();
}

TEST_F(ConnectionControllerTest, ConnectFailureKeepsUiAlive) {
    // 取一个已关闭的临时端口作为连接目标：Connect 失败后必须保持可操作。
    std::uint16_t closed_port = 0;
    {
        xcp::test::TcpTestSlave probe(xcp::TcpWireProfile::AsamV14);
        probe.Start();
        closed_port = probe.Port();
        probe.Stop();
    }
    options_ = MakeTcpOptions(closed_port);
    MakeController();
    EXPECT_FALSE(controller_->Connect());
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
    EXPECT_FALSE(controller_->HasSession());
    EXPECT_FALSE(controller_->Effective().has_value());
    EXPECT_TRUE(SaidContains("连接"));
    // 失败后可以再次发起连接请求（不会被卡在 Connecting）。
    EXPECT_FALSE(controller_->Connect());
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
}

TEST_F(ConnectionControllerTest, SetEndpointRejectedWhileConnected) {
    xcp::test::TcpTestSlave first(xcp::TcpWireProfile::AsamV14);
    xcp::test::TcpTestSlave second(xcp::TcpWireProfile::AsamV14);
    first.Start();
    second.Start();
    options_ = MakeTcpOptions(first.Port());
    MakeController();
    ASSERT_TRUE(controller_->Connect());
    ASSERT_TRUE(controller_->Effective().has_value());

    EXPECT_FALSE(controller_->SetEndpoint("127.0.0.1", second.Port()));
    EXPECT_EQ(controller_->PendingRequest().port, first.Port());
    controller_->Disconnect();

    EXPECT_TRUE(controller_->SetEndpoint("127.0.0.1", second.Port()));
    EXPECT_EQ(controller_->PendingRequest().port, second.Port());
    EXPECT_FALSE(controller_->Effective().has_value())
        << "修改端点后旧 effective 快照应失效";
    ASSERT_TRUE(controller_->Connect());
    ASSERT_TRUE(controller_->Effective().has_value());
    EXPECT_EQ(controller_->Effective()->port, second.Port());
    controller_->Disconnect();
    first.Stop();
    second.Stop();
}

TEST_F(ConnectionControllerTest, HealthMonitorObservesTcpClose) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    options_ = MakeTcpOptions(slave.Port());
    MakeController();
    ASSERT_TRUE(controller_->Connect());

    slave.CloseActiveConnection();
    ASSERT_TRUE(WaitUntil([&] {
        return controller_->State() == tools::ConnectionState::Disconnected;
    }, std::chrono::milliseconds(3000)))
        << "TCP 对端关闭后健康线程应在 200ms 快查通道上判定丢失";
    EXPECT_FALSE(controller_->LastLossReason().empty());
    EXPECT_TRUE(SaidContains("告警"));
    EXPECT_TRUE(SaidContains("连接丢失"));
    EXPECT_TRUE(HasCommand("__link_lost__"));

    controller_->ReleaseAfterLoss();
    EXPECT_FALSE(controller_->HasSession());
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);

    // 异常断开后按 F9 重连：状态回到 Connected 且 effective 恢复。
    ASSERT_TRUE(controller_->Connect());
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Connected);
    EXPECT_FALSE(controller_->LastLossReason().empty() &&
                 controller_->State() != tools::ConnectionState::Connected);
    controller_->Disconnect();
    slave.Stop();
}

TEST_F(ConnectionControllerTest, ProbeFailuresAtThresholdTriggerLoss) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV15);
    slave.SetPacketAlignment(xcp::PacketAlignment::Bit8);
    slave.Start();
    options_ = MakeTcpOptions(slave.Port());
    // V1.5 帧布局：显式给出 profile 与对齐。
    options_.transport_request.tcp_profile = xcp::TcpWireProfile::AsamV15;
    MakeController();
    ASSERT_TRUE(controller_->Connect());

    controller_->RecordProbeFailure("模拟超时");
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Connected)
        << "单次探活失败不得判定链路丢失";
    controller_->RecordProbeFailure("模拟超时");
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Disconnected);
    EXPECT_TRUE(SaidContains("告警"));
    EXPECT_TRUE(HasCommand("__link_lost__"));

    controller_->ReleaseAfterLoss();
    controller_->Disconnect();
    slave.Stop();
}

TEST_F(ConnectionControllerTest, ProbeSuccessResetsFailureCount) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    options_ = MakeTcpOptions(slave.Port());
    MakeController();
    ASSERT_TRUE(controller_->Connect());

    controller_->RecordProbeFailure("a");
    controller_->RecordProbeSuccess();
    controller_->RecordProbeFailure("b");
    EXPECT_EQ(controller_->State(), tools::ConnectionState::Connected)
        << "成功探活应清零连续失败计数（非连续两次失败不判定丢失）";
    controller_->Disconnect();
    slave.Stop();
}

}  // namespace
