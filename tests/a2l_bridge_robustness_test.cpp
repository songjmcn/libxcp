// =============================================================================
// a2l_bridge_robustness_test.cpp —— 蓝军整改桥接层回归（B1/B2/B6/B11）
//
// 依据 docs/review/BLUE-TEAM-REVIEW-2.0.0.md：
//   B1：注释剥离器必须跟踪字符串状态——描述串里的 "http://..." 或块注释起始符
//       不得吞掉同行 /include，循环 include 保护（预扫描）必须恢复生效；
//   B2：异步完成回调（消费者代码）抛异常绝不外抛——SDK 线程体 noexcept，
//       异常穿越即 std::terminate；加载结果须先交付、进程须存活；
//   B6：FIRST_PID + ODT 数超出 uint8 PID 编号空间（256）时 CreateDaqLayout
//       必须 fail-closed 返回结构化错误，不得静默回绕撞号；
//   B11：ListLoadWarnings 在快照未发布（加载中/失败）时经 ready 门返回空表。
// 语料全部内联（写到临时目录），不依赖 golden 夹具。
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "libxcp/a2l/a2l_bridge.hpp"

namespace {

using calmcar::xcp::a2l::A2lBridge;
using calmcar::xcp::a2l::ErrorCode;
using calmcar::xcp::a2l::LoadOptions;
using calmcar::xcp::a2l::Phase;
using calmcar::xcp::a2l::Result;

/// @brief 本测试专用的临时语料目录（与其它测试互不冲突）
std::filesystem::path CorpusDir() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "libxcp_bridge_robustness";
    std::filesystem::create_directories(dir);
    return dir;
}

/**
 * @brief 把内联 A2L 文本写到临时目录
 * @param name 文件名（不含目录；用例间互不冲突）
 * @param text A2L 文本
 * @return 写入后的完整路径；写失败时记录断言失败并返回空路径
 */
std::filesystem::path WriteCorpus(const std::string& name,
                                  std::string_view text) {
    const std::filesystem::path file = CorpusDir() / name;
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        ADD_FAILURE() << "无法写入测试 A2L：" << file;
        return {};
    }
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    return file;
}

/// @brief 最小 MOD_COMMON 块（各语料复用）
constexpr std::string_view kModCommon = R"ASAP2(/begin MOD_COMMON ""
  BYTE_ORDER MSB_LAST
  DATA_SIZE 8
  ALIGNMENT_BYTE 1
  ALIGNMENT_WORD 2
  ALIGNMENT_LONG 4
/end MOD_COMMON
)ASAP2";

/// @brief 最小 IF_DATA XCP 协议层 + UDP 端点（各语料复用）
constexpr std::string_view kIfDataXcpHead = R"ASAP2(/begin IF_DATA XCP
  /begin PROTOCOL_LAYER 0x100 1 1 5 5 5 1 1 8 64 BYTE_ORDER_MSB_LAST ADDRESS_GRANULARITY_BYTE /end PROTOCOL_LAYER
  /begin XCP_ON_UDP_IP 0x100 5555
    HOST_NAME "localhost"
  /end XCP_ON_UDP_IP
)ASAP2";

/// @brief 含 IF_DATA XCP 的最小可加载模块（B2 成功路径语料）
constexpr std::string_view kValidA2l = R"ASAP2(ASAP2_VERSION 1 71
/begin PROJECT robust ""
/begin MODULE m ""
)ASAP2";

/**
 * @brief 拼出完整的最小可加载 A2L（MOD_COMMON + IF_DATA XCP）
 * @return 语料文本
 */
std::string MakeValidA2l() {
    std::string text(kValidA2l);
    text += kModCommon;
    text += kIfDataXcpHead;
    text += "/end IF_DATA\n/end MODULE\n/end PROJECT\n";
    return text;
}

/**
 * @brief 写入循环 include 语料的两个环成员（a→b→a，仿 tests/data/a2l/cycle_*）
 */
void WriteCycleMembers() {
    WriteCorpus("cycle_a.a2l", R"ASAP2(ASAP2_VERSION 1 61
/begin PROJECT CycleA "cycle link a"
/include "cycle_b.a2l"
  /begin MODULE CYCLE_A "module a"
    /begin COMPU_METHOD CM_A "identity" IDENTICAL "%6.2" ""
    /end COMPU_METHOD
  /end MODULE
/end PROJECT
)ASAP2");
    WriteCorpus("cycle_b.a2l", R"ASAP2(ASAP2_VERSION 1 61
/begin PROJECT CycleB "cycle link b, closes the loop back to a"
/include "cycle_a.a2l"
  /begin MODULE CYCLE_B "module b"
    /begin COMPU_METHOD CM_B "identity" IDENTICAL "%6.2" ""
    /end COMPU_METHOD
  /end MODULE
/end PROJECT
)ASAP2");
}

/**
 * @brief 生成"描述串与 /include 同行"的环入口语料（B1 绕过样本形态）
 * @param name 入口文件名
 * @param description PROJECT 描述串内容（可含 URL、块注释起始符、转义引号）
 * @return 入口文件完整路径
 */
std::filesystem::path WriteCycleMain(const std::string& name,
                                     std::string_view description) {
    std::string text = "ASAP2_VERSION 1 61\n/begin PROJECT CycleProj \"";
    text += description;
    text += "\" /include \"cycle_a.a2l\"\n";
    text += R"ASAP2(
  /begin MODULE CYCLE_MAIN "entry module"
    /begin COMPU_METHOD CM_Y "identity" IDENTICAL "%6.2" ""
    /end COMPU_METHOD
  /end MODULE
/end PROJECT
)ASAP2";
    return WriteCorpus(name, text);
}

/**
 * @brief 断言"环入口被预扫描拒绝"：ParseFailed + Load 阶段 + 消息含 cycle
 * @param main_path 环入口语料路径
 */
void ExpectCycleRejected(const std::filesystem::path& main_path) {
    LoadOptions options;
    options.require_if_data_xcp = false;  // 环必须在解析前被拒，与 IF_DATA 无关
    auto loaded = A2lBridge::Load(main_path.string(), options);
    ASSERT_FALSE(loaded.HasValue()) << "循环 include 未被拒绝（保护失效）";
    const auto& err = loaded.ErrorInfo();
    EXPECT_EQ(err.code, ErrorCode::ParseFailed);
    EXPECT_EQ(err.phase, Phase::Load);
    EXPECT_NE(err.message.find("cycle"), std::string::npos)
        << "实际错误消息：" << err.message;
}

/**
 * @brief 生成含 STATIC DAQ + PREDEFINED 的语料（B6/B11 用）
 * @param first_pid FIRST_PID 声明值；负数 = 不声明（触发 B11 弱权威告警）
 * @param odt_count PREDEFINED 内 ODT 个数（每 ODT 一个条目）
 * @return 语料文本
 */
std::string MakeDaqCorpus(int first_pid, int odt_count) {
    std::string text = "ASAP2_VERSION 1 71\n/begin PROJECT daqpid \"\"\n";
    text += "/begin MODULE m \"\"\n";
    text += kModCommon;
    text += kIfDataXcpHead;
    text +=
        "/begin DAQ STATIC 3 2 0 OPTIMISATION_TYPE_DEFAULT "
        "ADDRESS_EXTENSION_DAQ IDENTIFICATION_FIELD_TYPE_ABSOLUTE "
        "GRANULARITY_ODT_ENTRY_SIZE_DAQ_BYTE 4 OVERLOAD_INDICATION_EVENT\n";
    text += "/begin EVENT ev \"ev\" 1 DAQ 1 2 3 1 /end EVENT\n";
    text += "/begin DAQ_LIST 0\nDAQ_LIST_TYPE DAQ\n";
    text += "MAX_ODT " + std::to_string(odt_count) + "\n";
    text += "MAX_ODT_ENTRIES 1\n";
    if (first_pid >= 0) {
        text += "FIRST_PID " + std::to_string(first_pid) + "\n";
    }
    text += "/begin PREDEFINED\n";
    for (int i = 1; i <= odt_count; ++i) {
        text += "/begin ODT " + std::to_string(i) + "\n";
        // 条目地址互不相同即可（ResolveDaqListSymbols 按地址回填，不阻断）
        text += "ODT_ENTRY 0 " + std::to_string(0x1000 + i * 4) + " 0 1 0\n";
        text += "/end ODT\n";
    }
    text += "/end PREDEFINED\n/end DAQ_LIST\n/end DAQ\n";
    text += "/end IF_DATA\n/end MODULE\n/end PROJECT\n";
    return text;
}

/**
 * @brief 生成大语料：N 个测量 + 未声明 FIRST_PID 的 DAQ 列表（B11 加载中窗口）
 * @param measurement_count 测量个数（撑开解析耗时，保证能观测到加载中状态）
 * @return 语料文本
 */
std::string MakeLargeCorpus(int measurement_count) {
    std::string text = "ASAP2_VERSION 1 71\n/begin PROJECT big \"\"\n";
    text += "/begin MODULE m \"\"\n";
    text += kModCommon;
    text +=
        "/begin COMPU_METHOD CM_ID \"identity\" IDENTICAL \"%6.2\" \"\"\n"
        "/end COMPU_METHOD\n";
    for (int i = 0; i < measurement_count; ++i) {
        text += "/begin MEASUREMENT M" + std::to_string(i) + " \"m\" UBYTE ";
        text += "CM_ID 0 0 0 255\n";
        text += "ECU_ADDRESS " + std::to_string(0x2000 + i) + "\n";
        text += "READ_WRITE\n/end MEASUREMENT\n";
    }
    text += kIfDataXcpHead;
    text +=
        "/begin DAQ STATIC 3 2 0 OPTIMISATION_TYPE_DEFAULT "
        "ADDRESS_EXTENSION_DAQ IDENTIFICATION_FIELD_TYPE_ABSOLUTE "
        "GRANULARITY_ODT_ENTRY_SIZE_DAQ_BYTE 4 OVERLOAD_INDICATION_EVENT\n";
    text += "/begin EVENT ev \"ev\" 1 DAQ 1 2 3 1 /end EVENT\n";
    // 不声明 FIRST_PID → 发布后必有一条弱权威告警（B11 阳性对照）
    text +=
        "/begin DAQ_LIST 0\nDAQ_LIST_TYPE DAQ\nMAX_ODT 1\nMAX_ODT_ENTRIES 1\n";
    text += "/begin PREDEFINED\n/begin ODT 1\n";
    text += "ODT_ENTRY 0 8192 0 1 0\n";
    text += "/end ODT\n/end PREDEFINED\n/end DAQ_LIST\n/end DAQ\n";
    text += "/end IF_DATA\n/end MODULE\n/end PROJECT\n";
    return text;
}

/**
 * @brief 轮询等待原子标志置位（异步回调完成信号）
 * @param flag 完成标志
 * @param timeout 最长等待时间
 * @return 是否在超时前置位
 */
bool WaitForFlag(const std::atomic<bool>& flag,
                 std::chrono::milliseconds timeout =
                     std::chrono::milliseconds(15000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!flag.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

}  // namespace

// -----------------------------------------------------------------------------
// B1：字符串状态跟踪——描述串内的注释记号不得吞掉同行 /include
// -----------------------------------------------------------------------------

/// @brief URL 描述串（含 //）与 /include 同行：环必须仍被预扫描拒绝
TEST(A2lBridgeRobustnessB1, UrlDescriptionDoesNotSwallowInclude) {
    WriteCycleMembers();
    const auto main_path =
        WriteCycleMain("b1_url_main.a2l", "see http://example.com");
    ASSERT_FALSE(main_path.empty());
    ExpectCycleRejected(main_path);
}

/// @brief 描述串内的块注释起始符是字面文本：不得开启块注释吞掉后续 include
TEST(A2lBridgeRobustnessB1, BlockCommentOpenerInsideStringIsLiteral) {
    WriteCycleMembers();
    const auto main_path =
        WriteCycleMain("b1_block_main.a2l", "see /* not a comment");
    ASSERT_FALSE(main_path.empty());
    ExpectCycleRejected(main_path);
}

/// @brief 串内 \" 转义不闭串：其后的 // 仍在串内，include 必须保留
TEST(A2lBridgeRobustnessB1, EscapedQuoteKeepsStringOpen) {
    WriteCycleMembers();
    const auto main_path =
        WriteCycleMain("b1_escape_main.a2l", R"DESC(a\"b // c)DESC");
    ASSERT_FALSE(main_path.empty());
    ExpectCycleRejected(main_path);
}

/// @brief 阳性对照：正常（无环）include 与 URL 描述同行时仍须加载成功
TEST(A2lBridgeRobustnessB1, NormalIncludeWithUrlDescriptionStillLoads) {
    WriteCorpus("b1_child_ok.a2l", R"ASAP2(ASAP2_VERSION 1 61
/begin PROJECT ChildOk "child"
  /begin MODULE CHILD_OK "child module"
    /begin COMPU_METHOD CM_C "identity" IDENTICAL "%6.2" ""
    /end COMPU_METHOD
  /end MODULE
/end PROJECT
)ASAP2");
    std::string text =
        "ASAP2_VERSION 1 61\n/begin PROJECT OkProj \"see "
        "http://example.com\" /include \"b1_child_ok.a2l\"\n";
    text += R"ASAP2(
  /begin MODULE OK_MAIN "entry module"
    /begin COMPU_METHOD CM_Y "identity" IDENTICAL "%6.2" ""
    /end COMPU_METHOD
  /end MODULE
/end PROJECT
)ASAP2";
    const auto main_path = WriteCorpus("b1_ok_main.a2l", text);
    ASSERT_FALSE(main_path.empty());
    LoadOptions options;
    options.require_if_data_xcp = false;  // 子模块无 IF_DATA，只验证 include 通路
    auto loaded = A2lBridge::Load(main_path.string(), options);
    ASSERT_TRUE(loaded.HasValue())
        << "正常 include 被误伤：" << loaded.ErrorInfo().message;
    EXPECT_EQ(loaded.Value()->Progress(), 100);
    EXPECT_NE(loaded.Value()->Database(), nullptr);
}

// -----------------------------------------------------------------------------
// B2：消费者回调抛异常——进程存活、结果先交付、快照不受影响
// -----------------------------------------------------------------------------

/// @brief 成功路径：回调内抛异常被桥接层吞掉，结果已交付且快照已发布
TEST(A2lBridgeRobustnessB2, AsyncCallbackThrowOnSuccessSurvives) {
    const auto file = WriteCorpus("b2_success.a2l", MakeValidA2l());
    ASSERT_FALSE(file.empty());
    std::atomic<bool> entered{false};
    std::atomic<bool> received_ok{false};
    LoadOptions options;
    auto accepted = A2lBridge::LoadAsync(
        file.string(), options, [&](Result<void> result) {
            // 回调运行在 SDK 线程：只做原子记录 + 抛异常，不做 gtest 断言
            received_ok.store(result.HasValue(), std::memory_order_release);
            entered.store(true, std::memory_order_release);
            throw std::runtime_error("consumer callback failure");
        });
    ASSERT_TRUE(accepted.HasValue())
        << "异步受理失败：" << accepted.ErrorInfo().message;
    auto bridge = std::move(accepted.Value());
    // 能走到这里即证明异常没有终止进程（修复前此处 std::terminate）
    ASSERT_TRUE(WaitForFlag(entered)) << "完成回调未在限时内到达";
    EXPECT_TRUE(received_ok.load(std::memory_order_acquire))
        << "回调抛异常前加载结果应已交付为成功";
    EXPECT_EQ(bridge->Progress(), 100);
    EXPECT_NE(bridge->Database(), nullptr) << "回调异常不得影响已发布快照";
    EXPECT_NE(bridge->XcpInfo(), nullptr);
}

/// @brief 失败路径：加载错误交付后回调抛异常，同样不得终止进程
TEST(A2lBridgeRobustnessB2, AsyncCallbackThrowOnFailureSurvives) {
    const auto missing = CorpusDir() / "b2_does_not_exist.a2l";
    std::filesystem::remove(missing);  // 确保不存在
    std::atomic<bool> entered{false};
    std::atomic<int> received_code{-1};
    LoadOptions options;
    auto accepted = A2lBridge::LoadAsync(
        missing.string(), options, [&](Result<void> result) {
            if (!result.HasValue()) {
                received_code.store(static_cast<int>(result.ErrorInfo().code),
                                    std::memory_order_release);
            }
            entered.store(true, std::memory_order_release);
            throw std::runtime_error("consumer callback failure on error");
        });
    ASSERT_TRUE(accepted.HasValue()) << "受理本身不应失败（错误异步交付）";
    auto bridge = std::move(accepted.Value());
    ASSERT_TRUE(WaitForFlag(entered)) << "失败回调未在限时内到达";
    EXPECT_EQ(received_code.load(std::memory_order_acquire),
              static_cast<int>(ErrorCode::IoError));
    EXPECT_EQ(bridge->Database(), nullptr);
    EXPECT_LT(bridge->Progress(), 100);
}

/// @brief 同步 Load 回归：nothrow new + try/catch 改造后正常路径不受影响
TEST(A2lBridgeRobustnessB2, SyncLoadPublishesSnapshot) {
    const auto file = WriteCorpus("b2_sync.a2l", MakeValidA2l());
    ASSERT_FALSE(file.empty());
    LoadOptions options;
    auto loaded = A2lBridge::Load(file.string(), options);
    ASSERT_TRUE(loaded.HasValue())
        << "同步加载失败：" << loaded.ErrorInfo().message;
    auto& bridge = *loaded.Value();
    EXPECT_EQ(bridge.Progress(), 100);
    EXPECT_NE(bridge.Database(), nullptr);
    EXPECT_NE(bridge.XcpInfo(), nullptr);
}

// -----------------------------------------------------------------------------
// B6：FIRST_PID + ODT 数越界 → fail-closed 结构化错误（路由语义不变）
// -----------------------------------------------------------------------------

/// @brief FIRST_PID=250 + 8 ODT = 258 > 256：必须拒绝（修复前静默回绕撞号）
TEST(A2lBridgeRobustnessB6, FirstPidPlusOdtCountOverflowRejected) {
    const auto file =
        WriteCorpus("b6_overflow.a2l", MakeDaqCorpus(250, 8));
    ASSERT_FALSE(file.empty());
    LoadOptions options;
    auto loaded = A2lBridge::Load(file.string(), options);
    ASSERT_TRUE(loaded.HasValue())
        << "加载本身应成功（校验在布局冻结步）：" << loaded.ErrorInfo().message;
    auto layout = loaded.Value()->CreateDaqLayout();
    ASSERT_FALSE(layout.HasValue()) << "越界 FIRST_PID 未被拒绝";
    EXPECT_EQ(layout.ErrorInfo().code, ErrorCode::BadArgument);
    EXPECT_EQ(layout.ErrorInfo().phase, Phase::Layout);
    EXPECT_NE(layout.ErrorInfo().message.find("256"), std::string::npos)
        << "实际错误消息：" << layout.ErrorInfo().message;
}

/// @brief 边界：FIRST_PID=255 + 1 ODT = 256 恰好占满编号空间，必须接受
TEST(A2lBridgeRobustnessB6, FirstPidBoundary256Accepted) {
    const auto file =
        WriteCorpus("b6_boundary.a2l", MakeDaqCorpus(255, 1));
    ASSERT_FALSE(file.empty());
    LoadOptions options;
    auto loaded = A2lBridge::Load(file.string(), options);
    ASSERT_TRUE(loaded.HasValue()) << loaded.ErrorInfo().message;
    auto layout = loaded.Value()->CreateDaqLayout();
    EXPECT_TRUE(layout.HasValue())
        << "边界值 256 被误拒：" << layout.ErrorInfo().message;
}

/// @brief 范围内常规布局不受影响（保护清单第2条：不改路由语义）
TEST(A2lBridgeRobustnessB6, NormalFirstPidRoutingUnchanged) {
    const auto file = WriteCorpus("b6_normal.a2l", MakeDaqCorpus(4, 2));
    ASSERT_FALSE(file.empty());
    LoadOptions options;
    auto loaded = A2lBridge::Load(file.string(), options);
    ASSERT_TRUE(loaded.HasValue()) << loaded.ErrorInfo().message;
    auto layout = loaded.Value()->CreateDaqLayout();
    EXPECT_TRUE(layout.HasValue())
        << "常规布局被误拒：" << layout.ErrorInfo().message;
}

// -----------------------------------------------------------------------------
// B11：ListLoadWarnings 的 ready 门——加载中/失败恒空，发布后可见
// -----------------------------------------------------------------------------

/// @brief 加载中窗口：快照未发布时告警表恒空；发布后弱权威告警可见
TEST(A2lBridgeRobustnessB11, WarningsEmptyWhileLoading) {
    // 2 万个测量撑开解析耗时，保证主线程能观测到"加载中"状态
    const auto file =
        WriteCorpus("b11_large.a2l", MakeLargeCorpus(20000));
    ASSERT_FALSE(file.empty());
    std::atomic<bool> done{false};
    LoadOptions options;
    auto accepted = A2lBridge::LoadAsync(
        file.string(), options,
        [&](Result<void>) { done.store(true, std::memory_order_release); });
    ASSERT_TRUE(accepted.HasValue())
        << "异步受理失败：" << accepted.ErrorInfo().message;
    auto bridge = std::move(accepted.Value());
    int pre_publish_samples = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        // 先取告警表、后读进度：ready 单调 false→true，若进度仍 <100，
        // 则先前的告警表采样必然落在发布前（避免采样竞态误报）
        const auto& warnings = bridge->ListLoadWarnings();
        const int progress = bridge->Progress();
        if (progress >= 100) {
            break;
        }
        EXPECT_TRUE(warnings.empty()) << "加载中不得暴露未装配的告警成员";
        ++pre_publish_samples;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_GT(pre_publish_samples, 0) << "未观测到加载中窗口（语料不够大？）";
    ASSERT_TRUE(WaitForFlag(done, std::chrono::milliseconds(30000)))
        << "异步加载未在限时内完成";
    EXPECT_EQ(bridge->Progress(), 100);
    EXPECT_FALSE(bridge->ListLoadWarnings().empty())
        << "发布后应可见 FIRST_PID 缺失的弱权威告警（门不得永久遮蔽）";
}

/// @brief 同步加载成功后告警立即可见（ready 门放行已发布快照）
TEST(A2lBridgeRobustnessB11, WarningsVisibleAfterSyncLoad) {
    const auto file =
        WriteCorpus("b11_sync.a2l", MakeDaqCorpus(-1, 1));
    ASSERT_FALSE(file.empty());
    LoadOptions options;
    auto loaded = A2lBridge::Load(file.string(), options);
    ASSERT_TRUE(loaded.HasValue()) << loaded.ErrorInfo().message;
    const auto& warnings = loaded.Value()->ListLoadWarnings();
    ASSERT_FALSE(warnings.empty());
    bool found = false;
    for (const auto& warning : warnings) {
        if (warning.subject == "DAQ_LIST 0" &&
            warning.code == ErrorCode::UnsupportedOperation) {
            found = true;
        }
    }
    EXPECT_TRUE(found) << "应含 DAQ_LIST 0 的 FIRST_PID 缺失告警";
}

/// @brief 异步加载失败（文件不存在）：ready 永不置位，告警表恒空
TEST(A2lBridgeRobustnessB11, WarningsEmptyAfterFailedAsyncLoad) {
    const auto missing = CorpusDir() / "b11_does_not_exist.a2l";
    std::filesystem::remove(missing);
    std::atomic<bool> done{false};
    LoadOptions options;
    auto accepted = A2lBridge::LoadAsync(
        missing.string(), options,
        [&](Result<void>) { done.store(true, std::memory_order_release); });
    ASSERT_TRUE(accepted.HasValue());
    auto bridge = std::move(accepted.Value());
    ASSERT_TRUE(WaitForFlag(done)) << "失败回调未在限时内到达";
    EXPECT_TRUE(bridge->ListLoadWarnings().empty());
    EXPECT_EQ(bridge->Database(), nullptr);
}
