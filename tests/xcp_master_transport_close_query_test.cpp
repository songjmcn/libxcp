// ============================================================================
// xcp_master_transport_close_query_test.cpp —— 连接断链查询接口专项测试
//
// 覆盖方案 §12.2（变更 2.2 库最小只读扩展）：
//   1. 连接成功后 IsTransportClosed()==false 且 TransportCloseReason() 为空；
//   2. TCP 对端关闭连接后（接收线程事件驱动）标志变 true、原因非空，
//      且后续命令抛出 Cancelled（既有语义不变）；
//   3. 新建 Master 重连后标志清零（不复用旧状态）；
//   4. UDP 本地 Close() → 标志 true；UDP 对端静默（超时）→ 标志仍 false
//      （UDP 无连接关闭事件，只能靠上层周期探活兜底）。
// ============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include "libxcp/tcp_transport.hpp"
#include "libxcp/udp_transport.hpp"
#include "libxcp/xcp_master.hpp"
#include "tcp_test_slave.hpp"
#include "udp_test_slave.hpp"

namespace {

namespace xcp = calmcar::xcp;

/** @brief 在超时内轮询条件（避免依赖固定 sleep 时序）。 */
template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

/** @brief 构造指向 127.0.0.1 TCP 测试从站的 Master。 */
std::unique_ptr<xcp::XcpMaster> MakeTcpMaster(std::uint16_t port) {
    xcp::TcpTransportConfig cfg;
    cfg.role = xcp::TcpRole::Master;
    cfg.remote_host = "127.0.0.1";
    cfg.remote_port = port;
    cfg.local_host = "127.0.0.1";
    cfg.local_port = 0;
    cfg.connect_timeout_ms = 2000;
    cfg.send_timeout_ms = 2000;
    cfg.wire_profile = xcp::TcpWireProfile::AsamV14;
    cfg.packet_alignment = xcp::PacketAlignment::Bit8;
    xcp::XcpMasterOptions options;
    options.autodetect_version = false;
    return std::make_unique<xcp::XcpMaster>(
        std::make_unique<xcp::TcpTransport>(cfg), options);
}

/** @brief 构造指向 127.0.0.1 UDP 测试从站的 Master，并导出底层 Transport。 */
std::unique_ptr<xcp::XcpMaster> MakeUdpMaster(std::uint16_t port,
                                              xcp::UdpTransport** out_transport,
                                              xcp::XcpMasterOptions options = {}) {
    xcp::UdpTransportConfig cfg;
    cfg.remote_host = "127.0.0.1";
    cfg.remote_port = port;
    cfg.local_host = "127.0.0.1";
    cfg.local_port = 0;
    cfg.receive_poll_interval_ms = 20;
    auto transport = std::make_unique<xcp::UdpTransport>(cfg);
    if (out_transport != nullptr) *out_transport = transport.get();
    options.autodetect_version = false;
    return std::make_unique<xcp::XcpMaster>(std::move(transport), options);
}

TEST(XcpMasterTransportCloseQueryTest, TcpConnectedHasNoCloseFlag) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    auto master = MakeTcpMaster(slave.Port());
    master->Connect();
    ASSERT_TRUE(master->IsConnected());
    EXPECT_FALSE(master->IsTransportClosed());
    EXPECT_TRUE(master->TransportCloseReason().empty());

    master->Disconnect();
    slave.Stop();
}

TEST(XcpMasterTransportCloseQueryTest, TcpPeerCloseSetsFlagAndReason) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    auto master = MakeTcpMaster(slave.Port());
    master->Connect();
    ASSERT_TRUE(master->IsConnected());
    ASSERT_FALSE(master->IsTransportClosed());

    // 对端直接关闭已建立的连接 → 传输层接收线程观察到 EOF 并回调
    // OnTransportClosed；无需等下一次命令超时。
    slave.CloseActiveConnection();
    ASSERT_TRUE(WaitFor([&] { return master->IsTransportClosed(); },
                        std::chrono::milliseconds(2000)))
        << "TCP 对端关闭后应在事件驱动路径上置位关闭标志";
    EXPECT_FALSE(master->TransportCloseReason().empty());

    // 既有语义：关闭后新发起的命令快速失败、绝不静默成功，也不被当作对端超时。
    // （在途等待由 OnTransportClosed 以 Cancelled 唤醒，见下一个用例；新命令
    // 发送侧直接报 TransportError「通道已关闭」。）
    bool threw = false;
    try {
        (void)master->ReadMemoryBytes(0x1000, 0x00, 1);
    } catch (const xcp::XcpException& error) {
        threw = true;
        EXPECT_NE(error.Category(), xcp::ErrorCategory::Timeout)
            << "通道已关闭不得被当作对端超时";
    }
    EXPECT_TRUE(threw);

    slave.Stop();
}

TEST(XcpMasterTransportCloseQueryTest, TcpPeerCloseWakesInFlightCommandAsCancelled) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    auto master = MakeTcpMaster(slave.Port());
    master->Connect();
    ASSERT_TRUE(master->IsConnected());

    // 令下一个响应丢失，让命令停在等待响应上；随后对端关闭连接 → 等待者必须
    // 以 Cancelled 唤醒（既有 F-11 语义回归，不设置超时装作超时）。
    // 故障注入的响应序号从 1 开始按全局计数：连接阶段的命令各有一个响应，
    // 故下一个响应序号 = 已收到的命令数 + 1。
    xcp::test::TcpFaultInjection fault;
    fault.drop_response_n = slave.CommandCount() + 1;
    slave.SetFaultInjection(fault);
    const std::size_t before = slave.CommandCount();

    std::atomic<int> category{-1};
    std::thread caller([&] {
        try {
            (void)master->ReadMemoryBytes(0x1000, 0x00, 1);
        } catch (const xcp::XcpException& error) {
            category.store(static_cast<int>(error.Category()));
        }
    });
    ASSERT_TRUE(WaitFor([&] { return slave.CommandCount() > before; },
                        std::chrono::milliseconds(2000)))
        << "读取命令应已发出并进入等待响应状态";
    slave.CloseActiveConnection();
    caller.join();

    EXPECT_EQ(category.load(), static_cast<int>(xcp::ErrorCategory::Cancelled))
        << "在途等待者应被 Transport 关闭以 Cancelled 唤醒，而非 Timeout";
    slave.Stop();
}

TEST(XcpMasterTransportCloseQueryTest, TcpNewMasterAfterReconnectIsClean) {
    xcp::test::TcpTestSlave slave(xcp::TcpWireProfile::AsamV14);
    slave.Start();
    {
        auto first = MakeTcpMaster(slave.Port());
        first->Connect();
        ASSERT_TRUE(first->IsConnected());
        slave.CloseActiveConnection();
        ASSERT_TRUE(WaitFor([&] { return first->IsTransportClosed(); },
                            std::chrono::milliseconds(2000)));
        EXPECT_FALSE(first->TransportCloseReason().empty());
    }
    // 新对象代表 F9 重连路径：不继承任何旧关闭状态。
    auto second = MakeTcpMaster(slave.Port());
    second->Connect();
    ASSERT_TRUE(second->IsConnected());
    EXPECT_FALSE(second->IsTransportClosed());
    EXPECT_TRUE(second->TransportCloseReason().empty());
    second->Disconnect();
    slave.Stop();
}

TEST(XcpMasterTransportCloseQueryTest, UdpLocalCloseSetsFlag) {
    xcp::test::UdpTestSlave slave;
    slave.Start();
    xcp::UdpTransport* transport = nullptr;
    auto master = MakeUdpMaster(slave.Port(), &transport);
    master->Connect();
    ASSERT_TRUE(master->IsConnected());
    EXPECT_FALSE(master->IsTransportClosed());

    // 本地主动关闭 Transport（等价于设备侧主动断开本地 socket）：
    // 接收线程退出前同样交付 OnTransportClosed。
    ASSERT_NE(transport, nullptr);
    transport->Close();
    EXPECT_TRUE(WaitFor([&] { return master->IsTransportClosed(); },
                        std::chrono::milliseconds(2000)));
    EXPECT_FALSE(master->TransportCloseReason().empty());
    slave.Stop();
}

TEST(XcpMasterTransportCloseQueryTest, UdpPeerSilenceKeepsFlagFalse) {
    xcp::test::UdpTestSlave slave;
    slave.Start();
    xcp::XcpMasterOptions options;
    options.timeouts.command_timeout = std::chrono::milliseconds(200);
    options.timeouts.max_retries = 0;
    auto master = MakeUdpMaster(slave.Port(), nullptr, options);
    master->Connect();
    ASSERT_TRUE(master->IsConnected());

    // 对端进程退出/拔线：UDP 无连接事件，本层观测不到任何关闭信号。
    slave.Stop();
    bool failed = false;
    try {
        (void)master->QueryStatus();
    } catch (const xcp::XcpException&) {
        failed = true;
    }
    EXPECT_TRUE(failed) << "对端静默时探活应超时失败";
    // 关键断言：UDP 静默不会让传输层标志变 true —— 链路丢失必须由上层
    // 周期 GET_STATUS 探活（连续 2 次失败）判定。
    EXPECT_FALSE(master->IsTransportClosed());
}

}  // namespace
