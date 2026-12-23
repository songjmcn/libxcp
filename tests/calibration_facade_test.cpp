/**
 * @file calibration_facade_test.cpp
 * @brief 批次 F3（C1/C2/C3）门面薄转发测试：XcpMaster 的标定闭环入口。
 *
 * 覆盖计划文档 §5 的四组断言：
 *   1. 转发等价：`VerifyMemoryBytes` 与 `MemoryAccess::VerifyBytes` 在相同
 *      脚本场景下逐字段一致（BUILD_CHECKSUM 命中 → Match；本地不可复现 →
 *      读回 Match；读回不符 → Mismatch；读回通信失败 → Indeterminate）。
 *   2. 持久化：`RequestCalibrationStore` 的 Completed / Pending / Unknown
 *      （观察期通信失败时不得重发 SET_REQUEST）/ UnsupportedFeature。
 *   3. 块写开关：`SetBlockModeEnabled(true)` 开启后走 DOWNLOAD/DOWNLOAD_NEXT
 *      块序列；协商不满足时退回逐帧 DOWNLOAD；默认关闭。
 *   4. 参数校验：空 expected、非 AG 整数倍、timeout<=0 → InvalidArgument。
 *
 * 下方的辅助函数与 `BlockSlave` 复制自 `tests/calibration_block_test.cpp`
 * 的匿名命名空间（该文件不导出测试夹具，本文件只读复用）。
 */

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "libxcp/checksum.hpp"
#include "libxcp/command_codec.hpp"
#include "libxcp/command_executor.hpp"
#include "libxcp/memory_access.hpp"
#include "libxcp/response_parser.hpp"
#include "libxcp/session.hpp"
#include "libxcp/xcp_master.hpp"
#include "mock_transport.hpp"

namespace calmcar::xcp {
namespace {

Bytes BytesOf(std::initializer_list<std::uint8_t> init) {
    return Bytes(init.begin(), init.end());
}

/// @brief 组装 CONNECT 响应（RES + 7 字节负载）
/// @param block_mode 是否声明 SLAVE_BLOCK_MODE（COMM_MODE_BASIC bit6）
Bytes ConnectResponse(AddressGranularity ag, ByteOrder order,
                      std::uint8_t max_cto, std::uint16_t max_dto,
                      bool block_mode) {
    std::uint8_t comm_mode = 0x00U;
    if (order == ByteOrder::Motorola) {
        comm_mode |= 0x01U;
    }
    comm_mode |= static_cast<std::uint8_t>(AgToCommModeBasicField(ag) << 1);
    if (block_mode) {
        comm_mode |= 0x40U;  // SLAVE_BLOCK_MODE
    }
    comm_mode |= 0x80U;  // OPTIONAL：允许后续可选命令
    Bytes out{static_cast<std::uint8_t>(PacketType::Res), 0x15U, comm_mode,
              max_cto};
    if (order == ByteOrder::Intel) {
        out.push_back(static_cast<std::uint8_t>(max_dto & 0xFFU));
        out.push_back(static_cast<std::uint8_t>((max_dto >> 8) & 0xFFU));
    } else {
        out.push_back(static_cast<std::uint8_t>((max_dto >> 8) & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(max_dto & 0xFFU));
    }
    out.push_back(0x10U);  // Protocol Layer Version
    out.push_back(0x10U);  // Transport Layer Version
    return out;
}

/// @brief GET_COMM_MODE_INFO 响应：MAX_BS 位于报文 byte4（解析器读 res_data[3]）
/// @param max_bs 从站可接受的最多块元素数
/// @param master_block_mode true 表示 COMM_MODE_OPTIONAL(bit0) 置位，即从站
///        能在 DAQ/STIM 之外接受 Master→Slave 的 DOWNLOAD 块序列
/// @note COMM_MODE_OPTIONAL 解析为报告的 byte2（res_data[1]）；其值 0x0E
///       表示 bit1/bit2/bit3 置位，若执行 `| 0x01` 会得到 0x0F，不再是 0x0E，
///       所以这里按位**重建**而非在 0x0E 上叠加，保证两种取值的位含义都正确。
Bytes CommModeInfoResponse(std::uint8_t max_bs,
                           bool master_block_mode = true) {
    const std::uint8_t optional = master_block_mode ? 0x0FU : 0x0EU;
    return Bytes{static_cast<std::uint8_t>(PacketType::Res), 0x00U, optional,
                 0x00U, max_bs, 0x02U, 0x08U, 0x13U};
}

/// @brief GET_STATUS 响应，可控制 STORE_CAL_REQ 位
/// @details 解析器把 res_data[0]（即报文 byte1）当 CURRENT_SESSION_STATUS，
///          STORE_CAL_REQ 在 bit0，故请求位必须写在 RES 之后的第一个字节。
Bytes GetStatusResponse(bool store_cal_req) {
    return Bytes{static_cast<std::uint8_t>(PacketType::Res),
                 static_cast<std::uint8_t>(store_cal_req ? 0x01U : 0x00U),
                 0x00U, 0x00U, 0x01U, 0x00U};
}

Bytes Err(ErrorCode code) {
    return Bytes{static_cast<std::uint8_t>(PacketType::Err),
                 static_cast<std::uint8_t>(code)};
}

/// @brief 从请求报文中按 Session 字节序解出 32 位地址（偏移 4）
Address ParseAddressAt4(BytesView packet, ByteOrder order) {
    if (order == ByteOrder::Intel) {
        return static_cast<Address>(packet[4]) |
               (static_cast<Address>(packet[5]) << 8) |
               (static_cast<Address>(packet[6]) << 16) |
               (static_cast<Address>(packet[7]) << 24);
    }
    return static_cast<Address>(packet[7]) |
           (static_cast<Address>(packet[6]) << 8) |
           (static_cast<Address>(packet[5]) << 16) |
           (static_cast<Address>(packet[4]) << 24);
}

/// @brief 从请求报文中解出 32 位字段（偏移 4，BUILD_CHECKSUM 的 Block size）
std::uint32_t ParseU32At4(BytesView packet, ByteOrder order) {
    if (order == ByteOrder::Intel) {
        return static_cast<std::uint32_t>(packet[4]) |
               (static_cast<std::uint32_t>(packet[5]) << 8) |
               (static_cast<std::uint32_t>(packet[6]) << 16) |
               (static_cast<std::uint32_t>(packet[7]) << 24);
    }
    return static_cast<std::uint32_t>(packet[7]) |
           (static_cast<std::uint32_t>(packet[6]) << 8) |
           (static_cast<std::uint32_t>(packet[5]) << 16) |
           (static_cast<std::uint32_t>(packet[4]) << 24);
}

/**
 * @brief 支持块传输 / BUILD_CHECKSUM / SET_REQUEST 的脚本化 Slave
 */
class BlockSlave {
public:
    BlockSlave(AddressGranularity ag, ByteOrder order, std::uint8_t max_cto,
               std::uint8_t max_bs, bool block_mode,
               bool master_block_mode = true)
        : m_ag_(ag),
          m_order_(order),
          m_max_cto_(max_cto),
          m_max_bs_(max_bs),
          m_block_mode_(block_mode),
          m_master_block_mode_(master_block_mode) {}

    void SetMemory(Address address, const Bytes& data) {
        for (std::size_t k = 0; k < data.size(); ++k) {
            m_memory_[address + static_cast<Address>(k)] = data[k];
        }
    }

    Bytes Peek(Address address, std::size_t bytes) const {
        Bytes out(bytes, 0x00U);
        for (std::size_t k = 0; k < bytes; ++k) {
            const auto it = m_memory_.find(address + static_cast<Address>(k));
            if (it != m_memory_.end()) {
                out[k] = it->second;
            }
        }
        return out;
    }

    /// @brief 令 BUILD_CHECKSUM 回 ERR_CMD_UNKNOWN
    void RejectBuildChecksum() { m_reject_build_checksum_ = true; }
    /// @brief 令 BUILD_CHECKSUM 回报指定类型，但校验和值可覆盖
    void SetChecksum(std::optional<std::uint8_t> type_override,
                     std::optional<std::uint32_t> value_override) {
        m_checksum_type_override_ = type_override;
        m_checksum_value_override_ = value_override;
    }
    /// @brief 令 SET_REQUEST 回 ERR_CMD_UNKNOWN
    void RejectSetRequest() { m_reject_set_request_ = true; }
    /// @brief 收到 SET_REQUEST 后，第 n 次 GET_STATUS 起 STORE_CAL_REQ 清除
    ///        （n=0 表示立即清除；n<0 表示永不清除）
    void SetStoreCalReqClearsAfter(int polls) { m_store_clears_after_ = polls; }

    /// @brief 块内中间帧若不应答，这里能观察到的"是否回了包"
    [[nodiscard]] int count(CommandCode code) const {
        const auto it = m_counts_.find(code);
        return it == m_counts_.end() ? 0 : it->second;
    }

    /// @brief 最近一次收到命令的 size 字段（DOWNLOAD / DOWNLOAD_NEXT）
    [[nodiscard]] std::vector<std::uint8_t> SizeFields() const {
        return m_size_fields_;
    }

    Bytes operator()(BytesView packet) {
        if (packet.empty()) {
            return {};
        }
        const auto cmd = static_cast<CommandCode>(packet[0]);
        ++m_counts_[cmd];

        switch (cmd) {
            case CommandCode::Connect:
                return ConnectResponse(m_ag_, m_order_, m_max_cto_, 0x0010U,
                                       m_block_mode_);
            case CommandCode::GetCommModeInfo:
                return CommModeInfoResponse(m_max_bs_, m_master_block_mode_);
            case CommandCode::GetStatus:
                return handleGetStatus();
            case CommandCode::Synch:
                return Err(ErrorCode::CmdSynch);
            case CommandCode::SetMta:
                m_mta_ = ParseAddressAt4(packet, m_order_);
                return Bytes{static_cast<std::uint8_t>(PacketType::Res)};
            case CommandCode::Download:
                return handleDownload(packet);
            case CommandCode::DownloadNext:
                return handleDownloadNext(packet);
            case CommandCode::ShortDownload:
                // 本测试用不到：一律拒绝，确保写入一定走块/分块通路
                return Err(ErrorCode::CmdUnknown);
            case CommandCode::ShortUpload:
                return handleShortUpload(packet);
            case CommandCode::Upload:
                return handleUpload(packet);
            case CommandCode::BuildChecksum:
                return handleBuildChecksum(packet);
            case CommandCode::SetRequest:
                return handleSetRequest(packet);
            default:
                return Err(ErrorCode::CmdUnknown);
        }
    }

private:
    std::size_t AgBytes() const { return AgToBytes(m_ag_); }
    std::size_t FrameCapacity() const {
        const std::size_t alignment =
            static_cast<std::size_t>(DownloadAlignmentBytes(m_ag_));
        return (static_cast<std::size_t>(m_max_cto_) - 2U - alignment) /
               AgBytes();
    }

    Bytes handleGetStatus() {
        const bool request_bit = m_store_requested_ &&
                                 (m_store_clears_after_ < 0 ||
                                  m_status_polls_ >= m_store_clears_after_);
        ++m_status_polls_;
        return GetStatusResponse(request_bit);
    }

    /// @brief 把从 packet 指定偏移起的若干元素写入镜像并推进 MTA
    void WriteElements(BytesView packet, std::size_t header,
                       std::size_t elements) {
        const auto ag_bytes = AgBytes();
        for (std::size_t k = 0; k < elements; ++k) {
            m_memory_[m_mta_ + static_cast<Address>(k)] =
                packet[header + k * ag_bytes];
        }
        m_mta_ += static_cast<Address>(elements);
    }

    Bytes handleDownload(BytesView packet) {
        if (packet.size() < 2U) {
            return Err(ErrorCode::CmdSyntax);
        }
        const auto block_elements = static_cast<std::size_t>(packet[1]);
        m_size_fields_.push_back(packet[1]);
        const std::size_t alignment =
            static_cast<std::size_t>(DownloadAlignmentBytes(m_ag_));
        const std::size_t header = 2U + alignment;
        const std::size_t capacity = FrameCapacity();
        if (block_elements == 0U) {
            return Err(ErrorCode::CmdSyntax);
        }
        if (!m_master_block_mode_ && block_elements > capacity) {
            // 未声明 MASTER_BLOCK_MODE(下载块) 却报超帧 size：
            // 按普通 DOWNLOAD 语义这是非法帧。
            // 这里**必须**看下载方向能力 bit0，而不是 CONNECT 的
            // SLAVE_BLOCK_MODE(bit6)：后者描述 Slave→Master 上传块。
            return Err(ErrorCode::CmdSyntax);
        }
        // 本帧实际承载的元素数 = min(块总元素数, 帧容量)
        const std::size_t in_frame =
            (block_elements < capacity) ? block_elements : capacity;
        const auto ag_bytes = AgBytes();
        if (header + in_frame * ag_bytes > packet.size()) {
            return Err(ErrorCode::CmdSyntax);
        }
        WriteElements(packet, header, in_frame);
        const std::size_t remaining = block_elements - in_frame;
        if (remaining == 0U) {
            return Bytes{static_cast<std::uint8_t>(PacketType::Res)};
        }
        m_block_remaining_ = remaining;
        // 块未结束：中间帧不应答
        return {};
    }

    Bytes handleDownloadNext(BytesView packet) {
        if (packet.size() < 2U) {
            return Err(ErrorCode::CmdSyntax);
        }
        const auto announced = static_cast<std::size_t>(packet[1]);
        m_size_fields_.push_back(packet[1]);
        if (m_block_remaining_ == 0U) {
            // 没有进行中的块就收到续帧：序号错
            return Err(ErrorCode::Sequence);
        }
        if (announced != m_block_remaining_) {
            // 规范：ERR_SEQUENCE 附期望元素数
            return Bytes{static_cast<std::uint8_t>(PacketType::Err),
                         static_cast<std::uint8_t>(ErrorCode::Sequence),
                         static_cast<std::uint8_t>(m_block_remaining_ &
                                                   0xFFU)};
        }
        const std::size_t alignment =
            static_cast<std::size_t>(DownloadAlignmentBytes(m_ag_));
        const std::size_t header = 2U + alignment;
        const std::size_t capacity = FrameCapacity();
        const std::size_t in_frame =
            (announced < capacity) ? announced : capacity;
        const auto ag_bytes = AgBytes();
        if (header + in_frame * ag_bytes > packet.size()) {
            return Err(ErrorCode::CmdSyntax);
        }
        WriteElements(packet, header, in_frame);
        const std::size_t remaining = announced - in_frame;
        m_block_remaining_ = remaining;
        if (remaining == 0U) {
            return Bytes{static_cast<std::uint8_t>(PacketType::Res)};
        }
        return {};
    }

    Bytes handleShortUpload(BytesView packet) {
        if (packet.size() < 8U) {
            return Err(ErrorCode::CmdSyntax);
        }
        const auto elements = static_cast<std::size_t>(packet[1]);
        const Address address = ParseAddressAt4(packet, m_order_);
        Bytes res{static_cast<std::uint8_t>(PacketType::Res)};
        for (std::size_t k = 0; k < elements; ++k) {
            const auto it = m_memory_.find(address + static_cast<Address>(k));
            res.push_back(it == m_memory_.end() ? 0x00U : it->second);
        }
        m_mta_ = address + static_cast<Address>(elements);
        return res;
    }

    Bytes handleUpload(BytesView packet) {
        if (packet.size() < 2U) {
            return Err(ErrorCode::CmdSyntax);
        }
        const auto elements = static_cast<std::size_t>(packet[1]);
        Bytes res{static_cast<std::uint8_t>(PacketType::Res)};
        for (std::size_t k = 0; k < elements; ++k) {
            const auto it = m_memory_.find(m_mta_ + static_cast<Address>(k));
            res.push_back(it == m_memory_.end() ? 0x00U : it->second);
        }
        m_mta_ += static_cast<Address>(elements);
        return res;
    }

    Bytes handleBuildChecksum(BytesView packet) {
        if (m_reject_build_checksum_) {
            return Err(ErrorCode::CmdUnknown);
        }
        if (packet.size() < 8U) {
            return Err(ErrorCode::CmdSyntax);
        }
        const auto block_size = ParseU32At4(packet, m_order_);
        if (block_size == 0U) {
            return Err(ErrorCode::CmdSyntax);
        }
        // 采集参与校验的字节（连续字节视图，不区分元素）
        Bytes region;
        region.reserve(static_cast<std::size_t>(block_size) * AgBytes());
        for (std::size_t k = 0; k < static_cast<std::size_t>(block_size); ++k) {
            for (std::size_t b = 0; b < AgBytes(); ++b) {
                const auto it = m_memory_.find(
                    m_mta_ + static_cast<Address>(k));
                region.push_back(it == m_memory_.end() ? 0x00U : it->second);
            }
        }
        const auto type = m_checksum_type_override_.value_or(
            static_cast<std::uint8_t>(CalibrationChecksumType::Add11));
        std::uint32_t value = 0U;
        if (m_checksum_value_override_.has_value()) {
            value = *m_checksum_value_override_;
        } else {
            const auto computed = ComputeXcpChecksum(
                ToChecksumType(type).value_or(CalibrationChecksumType::Add11),
                region);
            value = computed.value_or(0U);
        }
        // RES: [FF][type][reserved WORD][checksum DWORD]
        Bytes res{static_cast<std::uint8_t>(PacketType::Res), type};
        AppendU16(res, 0x0000U);
        AppendU32(res, value);
        m_mta_ += static_cast<Address>(block_size);
        return res;
    }

    Bytes handleSetRequest(BytesView packet) {
        if (m_reject_set_request_) {
            return Err(ErrorCode::CmdUnknown);
        }
        if (packet.size() < 4U) {
            return Err(ErrorCode::CmdSyntax);
        }
        if ((packet[1] & 0x01U) != 0U) {  // STORE_CAL_REQ
            m_store_requested_ = true;
            m_status_polls_ = 0;
        }
        return Bytes{static_cast<std::uint8_t>(PacketType::Res)};
    }

    void AppendU16(Bytes& out, std::uint16_t value) const {
        if (m_order_ == ByteOrder::Intel) {
            out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
            out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
        } else {
            out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
            out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
        }
    }
    void AppendU32(Bytes& out, std::uint32_t value) const {
        if (m_order_ == ByteOrder::Intel) {
            for (int i = 0; i < 4; ++i) {
                out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) &
                                                        0xFFU));
            }
        } else {
            for (int i = 3; i >= 0; --i) {
                out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) &
                                                        0xFFU));
            }
        }
    }

    AddressGranularity m_ag_;
    ByteOrder m_order_;
    std::uint8_t m_max_cto_;
    std::uint8_t m_max_bs_;
    bool m_block_mode_;         ///< COMM_MODE_BASIC bit6：Slave→Master 上传块
    bool m_master_block_mode_;  ///< COMM_MODE_OPTIONAL bit0：Master→Slave 下载块
    std::map<Address, std::uint8_t> m_memory_;
    Address m_mta_{0};
    std::size_t m_block_remaining_{0};
    std::vector<std::uint8_t> m_size_fields_;
    bool m_reject_build_checksum_{false};
    std::optional<std::uint8_t> m_checksum_type_override_;
    std::optional<std::uint32_t> m_checksum_value_override_;
    bool m_reject_set_request_{false};
    bool m_store_requested_{false};
    int m_store_clears_after_{0};
    int m_status_polls_{0};
    std::map<CommandCode, int> m_counts_;
};

// ---------------------------------------------------------------------------
// 夹具：门面路径（XcpMaster）与直调路径（MemoryAccess）
// ---------------------------------------------------------------------------

/// @brief 门面路径夹具：MockTransport + 脚本 Slave + XcpMaster 会话
struct FacadeRig {
    BlockSlave slave;                          ///< 脚本化从站
    std::set<CommandCode> silent;              ///< 命中即不应答的命令（模拟超时）
    test::MockTransport* transport{nullptr};   ///< 原始传输（拥有权在 master 内）
    std::unique_ptr<XcpMaster> master;         ///< 被测门面

    explicit FacadeRig(AddressGranularity ag = AddressGranularity::Byte,
                       ByteOrder order = ByteOrder::Intel,
                       std::uint8_t max_cto = 0x10U,
                       std::uint8_t max_bs = 0x04U, bool block_mode = true,
                       bool master_block_mode = true)
        : slave(ag, order, max_cto, max_bs, block_mode, master_block_mode) {
        auto owned = std::make_unique<test::MockTransport>();
        transport = owned.get();
        transport->SetResponse([this](BytesView packet) -> Bytes {
            if (!packet.empty() &&
                silent.count(static_cast<CommandCode>(packet[0])) > 0) {
                return {};
            }
            return slave(packet);
        });
        XcpMasterOptions options;
        options.timeouts = CommandTimeouts{std::chrono::milliseconds(40),
                                           std::chrono::milliseconds(40), 1};
        master =
            std::make_unique<XcpMaster>(std::move(owned), options);
        master->Connect();
    }
};

/// @brief 直调路径夹具：同一脚本 Slave 直接交给 CommandExecutor+MemoryAccess
struct DirectRig {
    BlockSlave slave;                 ///< 脚本化从站
    std::set<CommandCode> silent;     ///< 命中即不应答的命令（模拟超时）
    test::MockTransport transport;    ///< 传输
    Session session;                  ///< 会话
    CommandExecutor executor;         ///< 执行器
    MemoryAccess access;              ///< 直调对象

    explicit DirectRig(AddressGranularity ag = AddressGranularity::Byte,
                       ByteOrder order = ByteOrder::Intel,
                       std::uint8_t max_cto = 0x10U,
                       std::uint8_t max_bs = 0x04U, bool block_mode = true,
                       bool master_block_mode = true)
        : slave(ag, order, max_cto, max_bs, block_mode, master_block_mode),
          executor(transport, session,
                   CommandTimeouts{std::chrono::milliseconds(40),
                                   std::chrono::milliseconds(40), 1}),
          access(executor, session) {
        transport.SetResponse([this](BytesView packet) -> Bytes {
            if (!packet.empty() &&
                silent.count(static_cast<CommandCode>(packet[0])) > 0) {
                return {};
            }
            return slave(packet);
        });
        transport.Open(executor);
        (void)executor.ExecuteConnect(0x00);
        // 与 XcpMaster::Connect 对齐：门面在 OPTIONAL 可用时会取 CommModeInfo
        (void)executor.ExecuteGetCommModeInfo();
    }
};

/// @brief 生成确定性的测试数据
Bytes Pattern(std::size_t size) {
    Bytes out(size);
    for (std::size_t k = 0; k < size; ++k) {
        out[k] = static_cast<std::uint8_t>((k * 7U + 3U) & 0xFFU);
    }
    return out;
}

/// @brief 校验结果逐字段比较：门面转发必须与直调完全一致
void ExpectSameVerification(const CalibrationVerificationResult& facade,
                            const CalibrationVerificationResult& direct) {
    EXPECT_EQ(facade.status, direct.status);
    EXPECT_EQ(facade.method, direct.method);
    EXPECT_EQ(facade.checksum_type, direct.checksum_type);
    EXPECT_EQ(facade.slave_checksum, direct.slave_checksum);
    EXPECT_EQ(facade.local_checksum, direct.local_checksum);
}

/// @brief 持久化结果比较（polls 依赖轮询时点，不逐值比较）
void ExpectSameStore(const CalibrationStoreResult& facade,
                     const CalibrationStoreResult& direct) {
    EXPECT_EQ(facade.status, direct.status);
    EXPECT_EQ(facade.request_accepted, direct.request_accepted);
}

// ---------------------------------------------------------------------------
// 1. C1：VerifyMemoryBytes 薄转发（与 MemoryAccess 直调等价）
// ---------------------------------------------------------------------------

TEST(CalibrationFacadeTest, VerifyForwardsSlaveChecksumLikeMemoryAccess) {
    FacadeRig facade;
    DirectRig direct;
    const Bytes expected = Pattern(100);
    facade.slave.SetMemory(0x0100, expected);
    direct.slave.SetMemory(0x0100, expected);

    const auto f = facade.master->VerifyMemoryBytes(0x0100, 0x00, expected);
    const auto d = direct.access.VerifyBytes(0x0100, 0x00, expected);

    ExpectSameVerification(f, d);
    EXPECT_EQ(f.status, CalibrationVerificationStatus::Match);
    EXPECT_EQ(f.method, CalibrationVerificationMethod::SlaveChecksum);
    EXPECT_GT(facade.slave.count(CommandCode::BuildChecksum), 0);
    EXPECT_EQ(facade.slave.count(CommandCode::Upload), 0);
}

TEST(CalibrationFacadeTest, VerifyFallsBackToReadbackLikeMemoryAccess) {
    FacadeRig facade;
    DirectRig direct;
    const Bytes expected = Pattern(64);
    facade.slave.SetMemory(0x0200, expected);
    direct.slave.SetMemory(0x0200, expected);
    // CRC_32 本地无法复现 → 必须走下路读回比较
    facade.slave.SetChecksum(
        static_cast<std::uint8_t>(CalibrationChecksumType::Crc32),
        std::nullopt);
    direct.slave.SetChecksum(
        static_cast<std::uint8_t>(CalibrationChecksumType::Crc32),
        std::nullopt);

    const auto f = facade.master->VerifyMemoryBytes(0x0200, 0x00, expected);
    const auto d = direct.access.VerifyBytes(0x0200, 0x00, expected);

    ExpectSameVerification(f, d);
    EXPECT_EQ(f.status, CalibrationVerificationStatus::Match);
    EXPECT_EQ(f.method, CalibrationVerificationMethod::Readback);
    EXPECT_EQ(f.checksum_type, std::nullopt);
}

TEST(CalibrationFacadeTest, VerifyReportsMismatchLikeMemoryAccess) {
    FacadeRig facade;
    DirectRig direct;
    const Bytes expected = Pattern(32);
    facade.slave.SetMemory(0x0300, expected);
    direct.slave.SetMemory(0x0300, expected);
    Bytes different = expected;
    different[5] ^= 0xFFU;

    const auto f = facade.master->VerifyMemoryBytes(0x0300, 0x00, different);
    const auto d = direct.access.VerifyBytes(0x0300, 0x00, different);

    ExpectSameVerification(f, d);
    EXPECT_EQ(f.status, CalibrationVerificationStatus::Mismatch);
}

TEST(CalibrationFacadeTest, VerifyReturnsIndeterminateWhenReadbackFails) {
    FacadeRig facade;
    DirectRig direct;
    const Bytes expected = Pattern(16);
    facade.slave.SetMemory(0x0400, expected);
    direct.slave.SetMemory(0x0400, expected);
    // 强制读回路径，并让 UPLOAD 全部丢包（无应答 → 超时）
    for (BlockSlave* s : {&facade.slave, &direct.slave}) {
        s->RejectBuildChecksum();
    }
    facade.silent.insert(CommandCode::Upload);
    facade.silent.insert(CommandCode::ShortUpload);
    direct.silent.insert(CommandCode::Upload);
    direct.silent.insert(CommandCode::ShortUpload);

    const auto f = facade.master->VerifyMemoryBytes(0x0400, 0x00, expected);
    const auto d = direct.access.VerifyBytes(0x0400, 0x00, expected);

    ExpectSameVerification(f, d);
    EXPECT_EQ(f.status, CalibrationVerificationStatus::Indeterminate);
    EXPECT_EQ(f.method, CalibrationVerificationMethod::Readback);
}

// ---------------------------------------------------------------------------
// 2. C2：RequestCalibrationStore 薄转发
// ---------------------------------------------------------------------------

TEST(CalibrationFacadeTest, StoreReportsCompletedLikeMemoryAccess) {
    FacadeRig facade;
    DirectRig direct;
    facade.slave.SetStoreCalReqClearsAfter(1);
    direct.slave.SetStoreCalReqClearsAfter(1);

    const auto f =
        facade.master->RequestCalibrationStore(std::chrono::milliseconds(500));
    const auto d =
        direct.access.RequestCalibrationStore(std::chrono::milliseconds(500));

    ExpectSameStore(f, d);
    EXPECT_EQ(f.status, CalibrationStoreStatus::Completed);
    EXPECT_TRUE(f.request_accepted);
    EXPECT_GE(f.polls, 1U);
    EXPECT_EQ(facade.slave.count(CommandCode::SetRequest), 1);
    EXPECT_EQ(direct.slave.count(CommandCode::SetRequest), 1);
}

TEST(CalibrationFacadeTest, StoreReportsPendingWhileStatusBitStaysSet) {
    FacadeRig facade;
    DirectRig direct;
    facade.slave.SetStoreCalReqClearsAfter(-1);  // 永不完成
    direct.slave.SetStoreCalReqClearsAfter(-1);

    const auto f = facade.master->RequestCalibrationStore(
        std::chrono::milliseconds(80));
    const auto d =
        direct.access.RequestCalibrationStore(std::chrono::milliseconds(80));

    ExpectSameStore(f, d);
    EXPECT_EQ(f.status, CalibrationStoreStatus::Pending);
    EXPECT_TRUE(f.request_accepted);
    EXPECT_GE(f.polls, 1U);
    EXPECT_EQ(facade.slave.count(CommandCode::SetRequest), 1);
}

TEST(CalibrationFacadeTest, StoreIsUnknownOnObservationFailureAndDoesNotResend) {
    FacadeRig facade;
    DirectRig direct;
    facade.slave.SetStoreCalReqClearsAfter(-1);
    direct.slave.SetStoreCalReqClearsAfter(-1);
    // SET_REQUEST 正常应答；其后的 GET_STATUS 全部丢包
    facade.silent.insert(CommandCode::GetStatus);
    direct.silent.insert(CommandCode::GetStatus);

    const auto f = facade.master->RequestCalibrationStore(
        std::chrono::milliseconds(200));
    const auto d =
        direct.access.RequestCalibrationStore(std::chrono::milliseconds(200));

    ExpectSameStore(f, d);
    EXPECT_EQ(f.status, CalibrationStoreStatus::Unknown);
    EXPECT_TRUE(f.request_accepted);
    EXPECT_EQ(f.polls, 0U);
    // Unknown：请求可能已生效，绝不能盲重发 SET_REQUEST
    EXPECT_EQ(facade.slave.count(CommandCode::SetRequest), 1);
    EXPECT_EQ(direct.slave.count(CommandCode::SetRequest), 1);
}

TEST(CalibrationFacadeTest, StoreRaisesUnsupportedFeatureWithoutFallback) {
    FacadeRig facade;
    DirectRig direct;
    facade.slave.RejectSetRequest();
    direct.slave.RejectSetRequest();

    try {
        (void)facade.master->RequestCalibrationStore(
            std::chrono::milliseconds(50));
        FAIL() << "应当抛出 UnsupportedFeature";
    } catch (const XcpException& e) {
        EXPECT_EQ(e.Category(), ErrorCategory::UnsupportedFeature);
    }
    try {
        (void)direct.access.RequestCalibrationStore(
            std::chrono::milliseconds(50));
        FAIL() << "应当抛出 UnsupportedFeature";
    } catch (const XcpException& e) {
        EXPECT_EQ(e.Category(), ErrorCategory::UnsupportedFeature);
    }
    // 没有可用的后备：不自动重试 SET_REQUEST，也不发任何替代命令
    EXPECT_EQ(facade.slave.count(CommandCode::SetRequest), 1);
    EXPECT_EQ(direct.slave.count(CommandCode::SetRequest), 1);
}

// ---------------------------------------------------------------------------
// 3. C3：块写开关薄转发
// ---------------------------------------------------------------------------

TEST(CalibrationFacadeTest, BlockModeDisabledByDefaultUsesChunkedDownload) {
    FacadeRig rig;
    const Bytes data = Pattern(100);
    rig.master->WriteMemoryBytes(0x0100, 0x00, data);
    EXPECT_EQ(rig.slave.count(CommandCode::DownloadNext), 0);
    EXPECT_GT(rig.slave.count(CommandCode::Download), 0);
    EXPECT_EQ(rig.slave.Peek(0x0100, 100), data);
}

TEST(CalibrationFacadeTest, BlockModeEnabledUsesDownloadBlockSequence) {
    FacadeRig rig;
    const Bytes data = Pattern(100);
    rig.master->SetBlockModeEnabled(true);
    rig.master->WriteMemoryBytes(0x0100, 0x00, data);

    // MAX_CTO=16 / AG=BYTE → 每帧 14 元素；MAX_BS=4 → 每块 56 元素
    // 100 字节 = 56 + 44：每块首帧 DOWNLOAD，其余 DOWNLOAD_NEXT
    EXPECT_EQ(rig.slave.count(CommandCode::Download), 2);
    EXPECT_EQ(rig.slave.count(CommandCode::DownloadNext), 6);
    const std::vector<std::uint8_t> expected_sizes{56, 42, 28, 14,
                                                   44, 30, 16, 2};
    EXPECT_EQ(rig.slave.SizeFields(), expected_sizes);
    EXPECT_EQ(rig.slave.Peek(0x0100, 100), data);
}

TEST(CalibrationFacadeTest, BlockModeEnabledFallsBackWhenNotNegotiated) {
    // 从站未声明 Master→Slave 块能力（COMM_MODE_OPTIONAL bit0 = 0）
    FacadeRig rig(AddressGranularity::Byte, ByteOrder::Intel, 0x10U, 0x04U,
                  true, /*master_block_mode=*/false);
    rig.master->SetBlockModeEnabled(true);
    rig.master->WriteMemoryBytes(0x0100, 0x00, Pattern(100));

    EXPECT_EQ(rig.slave.count(CommandCode::DownloadNext), 0);
    EXPECT_GT(rig.slave.count(CommandCode::Download), 0);
}

// ---------------------------------------------------------------------------
// 4. 参数校验：与直调同样的 InvalidArgument
// ---------------------------------------------------------------------------

TEST(CalibrationFacadeTest, VerifyRejectsEmptyExpected) {
    FacadeRig facade;
    DirectRig direct;
    // 空期望值在任何命令发出前就被拦下：直接抛 InvalidArgument
    try {
        (void)facade.master->VerifyMemoryBytes(0x0500, 0x00, Bytes{});
        FAIL() << "应当抛出 InvalidArgument";
    } catch (const XcpException& e) {
        EXPECT_EQ(e.Category(), ErrorCategory::InvalidArgument);
    }
    EXPECT_THROW((void)direct.access.VerifyBytes(0x0500, 0x00, Bytes{}),
                 XcpException);
}

TEST(CalibrationFacadeTest, VerifyRejectsNonAlignedLength) {
    FacadeRig facade(AddressGranularity::Word);
    DirectRig direct(AddressGranularity::Word);
    const Bytes odd{0x01U, 0x02U, 0x03U};
    try {
        (void)facade.master->VerifyMemoryBytes(0x0500, 0x00, odd);
        FAIL() << "应当抛出 InvalidArgument";
    } catch (const XcpException& e) {
        EXPECT_EQ(e.Category(), ErrorCategory::InvalidArgument);
    }
    EXPECT_THROW((void)direct.access.VerifyBytes(0x0500, 0x00, odd),
                 XcpException);
}

TEST(CalibrationFacadeTest, StoreRejectsZeroTimeout) {
    FacadeRig facade;
    DirectRig direct;
    try {
        (void)facade.master->RequestCalibrationStore(
            std::chrono::milliseconds(0));
        FAIL() << "应当抛出 InvalidArgument";
    } catch (const XcpException& e) {
        EXPECT_EQ(e.Category(), ErrorCategory::InvalidArgument);
    }
    EXPECT_THROW((void)direct.access.RequestCalibrationStore(
                     std::chrono::milliseconds(0)),
                 XcpException);
}

}  // namespace
}  // namespace calmcar::xcp
