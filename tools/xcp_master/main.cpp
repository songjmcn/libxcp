/**
 * @file main.cpp
 * @brief 通用 XCP on UDP Master 命令行工具。
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <ctime>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <ftxui/component/component.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include <nlohmann/json.hpp>

#include "calibration_policy.hpp"
#include "cli_options.hpp"
#include "cli_selection.hpp"
#include "connection_controller.hpp"
#include "connection_policy.hpp"
#include "include_resolver.hpp"
#include "mcap_recorder.hpp"
#include "transport_sniff.hpp"
#include "preview_refresh.hpp"
#include "project_file.hpp"
#include "windowed_menu.hpp"
#include "calibration_view.hpp"
#include "symbol_display.hpp"
#include "tui_model.hpp"
#include "libxcp/a2l/a2l_bridge.hpp"
#include "libxcp/a2l/ia2l_database.hpp"
#include "libxcp/a2l_tcp_alignment.hpp"
#include "libxcp/measurement/measurement_planner.hpp"
#include "libxcp/measurement/measurement_session.hpp"
#include "libxcp/transport_selection.hpp"
#include "libxcp/trusted_a2l_snapshot.hpp"
#include "libxcp/log.hpp"
#include "libxcp/tcp_framing_candidates.hpp"
#include "libxcp/tcp_framing_negotiation.hpp"
#include "libxcp/tcp_framing_verdict.hpp"
#include "libxcp/tcp_framing_verification.hpp"
#include "libxcp/tcp_transport.hpp"
#include "libxcp/udp_transport.hpp"
#include "a2l/a2l_measurement_database.hpp"

#if LIBXCP_ENABLE_LOG
#include "program_logging.hpp"
#endif
#include "a2l/event_bound_measurement_database.hpp"
#include "libxcp/measurement/measurement_runtime_profile.hpp"
#include "libxcp/xcp_master.hpp"
#include "symbol_policy.hpp"

namespace {

/** @brief 数组详情每页读取的连续元素数量。 */
constexpr std::uint64_t kArrayPageSize = 8U;

/** @brief 单帧界面构建耗时超过该值（毫秒）时才逐帧写日志。 */
constexpr double kFramePerfWarnMs = 50.0;

/** @brief 界面渲染汇总日志的输出周期（秒）。 */
constexpr double kFramePerfWindowSeconds = 1.0;

/**
 * @brief 轻量单调时钟计时器，用于性能日志。
 *
 * 只依赖 steady_clock，不参与业务逻辑；拷贝语义由编译器生成，
 * 拷贝后两个对象都从各自构造时刻或拷贝时刻继续计时。
 */
class PerfStopwatch {
public:
    /** @brief 从当前时刻开始计时。 */
    PerfStopwatch() : started_(std::chrono::steady_clock::now()) {}

    /**
     * @brief 返回自计时起点以来的毫秒数。
     * @return 以毫秒为单位、单调递增的经过时间。
     */
    [[nodiscard]] double ElapsedMs() const {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - started_)
            .count();
    }

    /**
     * @brief 返回自计时起点以来的秒数。
     * @return 以秒为单位、单调递增的经过时间。
     */
    [[nodiscard]] double ElapsedSeconds() const {
        return ElapsedMs() / 1000.0;
    }

private:
    std::chrono::steady_clock::time_point started_; /**< 计时起点。 */
};

/** @brief 判断标准输入和输出是否连接到交互终端。 */
bool IsInteractiveTerminal() {
#if defined(_WIN32)
    return _isatty(_fileno(stdin)) != 0 && _isatty(_fileno(stdout)) != 0;
#else
    return isatty(fileno(stdin)) != 0 && isatty(fileno(stdout)) != 0;
#endif
}

/** @brief 返回本地时分秒时间戳，用于变量预览中的最后更新时间。 */
std::string LocalTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    std::ostringstream output;
    output << std::put_time(&local, "%H:%M:%S");
    return output.str();
}

using calmcar::xcp::DaqEventExpectation;
using calmcar::xcp::Address;
using calmcar::xcp::AddressExtension;
using calmcar::xcp::ApplyMeasurementRuntimeProfile;
using calmcar::xcp::BuildMeasurementRuntimeProfile;
using calmcar::xcp::ByteCount;
using calmcar::xcp::Bytes;
using calmcar::xcp::IdentificationFieldType;
using calmcar::xcp::MeasurementDaqCapabilities;
using calmcar::xcp::MeasurementFrame;
using calmcar::xcp::MeasurementPlanner;
using calmcar::xcp::MeasurementRuntimeProfile;
using calmcar::xcp::MeasurementSession;
using calmcar::xcp::XcpMaster;
using calmcar::xcp::a2l::A2lBridge;
using calmcar::xcp::a2l::CharacteristicType;
using calmcar::xcp::a2l::PhysicalValue;
using calmcar::xcp::a2l::SymbolInfo;
using calmcar::xcp::a2l::SymbolKind;
using calmcar::xcp::tools::BuildPreviewRows;
using calmcar::xcp::tools::PreviewRow;
using calmcar::xcp::tools::PreviewRowSource;
using calmcar::xcp::tools::TuiLayoutMetrics;

/** @brief 复用 cli_options.hpp 的选项结构（从 main.cpp 抽出）。 */
using calmcar::xcp::tools::Options;

void PrintUsage(std::ostream& out) {
    out << "Usage: xcp_master --a2l <path> --host <IPv4> --port <1..65535> "
           "[--module <name>] [--mode poll|daq] [--interval-ms <ms>]\n"
           "                  [--transport udp|tcp] [--tcp-profile "
           "asam-v1.5|asam-v1.4|auto|auto-legacy] [--packet-alignment 8|16|32]\n"
           "                  [--protocol-version 1.2|1.3|1.4|1.5] "
           "[--transport-version 1.4|1.5] [--preset xcplite]\n"
           "                  [--a2l-trusted-snapshot-root <dir>]\n"
           "                  [-c <file> | --config <file>]\n"
           "       xcp_master --help\n"
           "-c/--config: load a project file previously written by the `save` "
           "command. The file supplies defaults; command-line options override "
           "it, so one project file works with several temporary overrides. "
           "Observe/calibrate lists stored in the file are registered at "
           "startup (observe targets are listed, not auto-watched).\n"
           "poll: --interval-ms is the target polling cycle (default 500 ms).\n"
           "daq: event-driven; --interval-ms is invalid. The DTO layout is "
           "selected automatically from the slave's reported identification "
           "field type (DAQ_KEY_BYTE); no profile option is needed.\n"
           "tcp: --tcp-profile is mandatory for explicit selection and is never "
           "inferred from the A2L or from version numbers. asam-v1.5 currently "
           "requires an explicit --packet-alignment; an untrusted A2L alignment "
           "is not used as configuration.\n"
           "tcp auto: builds a candidate list (A2L evidence only reorders it), "
           "then verifies each candidate on a brand-new connection with the real "
           "protocol stack; the first ACCEPTED candidate wins and the session "
           "reconnects. Exit codes: 0 resolved, 3 all candidates rejected by the "
           "peer, 4 no protocol-level reply (address/port/peer check needed).\n"
           "tcp auto-legacy: tries candidates on separate connections and "
           "keeps the first compatible result; this is not unique detection "
           "and may affect the ECU session.\n"
           "--a2l-trusted-snapshot-root: directory used to stage a private A2L "
           "copy (default: <exe dir>/tmp). It must be writable only by the "
           "current user; if its ACL/links cannot be proven, A2L-based TCP "
           "alignment stays untrusted.\n"
           "--host/--port may be omitted for both transports when the A2L "
           "declares the endpoint (XCP_ON_TCP_IP for tcp, XCP_ON_UDP_IP for "
           "udp); a declared endpoint is only used when --transport was not "
           "given explicitly.\n"
           "When --transport is omitted, xcp_master loads the A2L and tries "
           "every declared endpoint (TCP framing candidates first) and keeps "
           "the first one that answers; --transport udp/tcp cancels the sniff "
           "and keeps the explicit choice.\n"
           "Interactive connection commands: connect | disconnect | reconnect | "
           "endpoint [host port] (endpoint can only be changed while "
           "disconnected); F9 connect/reconnect, F10 disconnect. Startup does "
           "not connect: press F9 or type connect to start.\n";
}

bool ParseUnsigned(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    std::uint64_t parsed = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (parsed >
            (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return false;
        }
        parsed = parsed * 10U + digit;
    }
    value = parsed;
    return true;
}

std::optional<Options> ParseOptions(int argc, char** argv, bool& help,
                                    std::string& error) {
    Options options;
    help = false;
    // 是否显式写下了 --transport：只有显式写作才能压过 --preset 隐含的 tcp，
    // 且判断放在循环之后，避免"选项顺序不同、结果不同"的顺序依赖。
    bool transport_explicit = false;
    bool tcp_profile_seen = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key(argv[i]);
        if (key == "--help" || key == "-h") {
            help = true;
            return options;
        }
        if (i + 1 >= argc) {
            error = "missing value for " + std::string(key);
            return std::nullopt;
        }
        const std::string value(argv[++i]);
        if (key == "--config" || key == "-c") {
            // 重复指定即拒绝：与 `--tcp-profile` 一致，避免静默覆盖。
            if (options.config_explicit) {
                error = "--config must not be specified more than once";
                return std::nullopt;
            }
            if (value.empty()) {
                error = "--config must not be empty";
                return std::nullopt;
            }
            options.config_path = value;
            options.config_explicit = true;
        } else if (key == "--a2l") {
            options.a2l_path = value;
        } else if (key == "--a2l-trusted-snapshot-root") {
            if (value.empty()) {
                error = "--a2l-trusted-snapshot-root must not be empty";
                return std::nullopt;
            }
            options.a2l_snapshot_root = value;
        } else if (key == "--host") {
            options.host = value;
            options.host_explicit = true;
        } else if (key == "--port") {
            std::uint64_t parsed = 0;
            if (!ParseUnsigned(value, parsed) || parsed == 0 ||
                parsed > 65535) {
                error = "--port must be in range 1..65535";
                return std::nullopt;
            }
            options.port = static_cast<std::uint16_t>(parsed);
            options.port_explicit = true;
        } else if (key == "--module") {
            options.module = value;
            options.module_explicit = true;
        } else if (key == "--interval-ms") {
            std::uint64_t parsed = 0;
            if (!ParseUnsigned(value, parsed) || parsed == 0 ||
                parsed > static_cast<std::uint64_t>(
                             std::chrono::milliseconds::max().count())) {
                error = "--interval-ms must be a positive integer";
                return std::nullopt;
            }
            options.interval = std::chrono::milliseconds(parsed);
            options.interval_explicit = true;
        } else if (key == "--mode") {
            if (value != "poll" && value != "daq") {
                error = "--mode must be poll or daq";
                return std::nullopt;
            }
            options.mode = value;
            options.mode_explicit = true;
        } else if (key == "--transport") {
            const auto parsed = calmcar::xcp::tools::ParseTransportKind(value);
            if (!parsed.has_value()) {
                error = "--transport must be udp or tcp";
                return std::nullopt;
            }
            options.transport_request.transport = *parsed;
            transport_explicit = true;
            options.transport_cli_explicit = true;
        } else if (key == "--tcp-profile") {
            // 不允许后一个参数静默覆盖严格模式并触发旧式试连。
            if (tcp_profile_seen) {
                error = "--tcp-profile must not be specified more than once";
                return std::nullopt;
            }
            tcp_profile_seen = true;
            if (value == "auto") {
                options.transport_request.tcp_profile_auto = true;
            } else if (value == "auto-legacy") {
                options.transport_request.tcp_profile_auto_legacy = true;
            options.transport_detail_explicit = true;
            } else {
                const auto parsed =
                    calmcar::xcp::tools::ParseTcpWireProfileText(value);
                if (!parsed.has_value()) {
                    error = "--tcp-profile must be asam-v1.5, asam-v1.4, auto "
                            "or auto-legacy";
                    return std::nullopt;
                }
                options.transport_request.tcp_profile = *parsed;
            options.transport_detail_explicit = true;
            }
        } else if (key == "--packet-alignment") {
            const auto parsed =
                calmcar::xcp::tools::ParseAlignmentBitsText(value);
            if (!parsed.has_value()) {
                error = "--packet-alignment must be 8, 16 or 32";
                return std::nullopt;
            }
            options.transport_request.packet_alignment_bits = *parsed;
            options.transport_detail_explicit = true;
        } else if (key == "--protocol-version") {
            const auto parsed = calmcar::xcp::tools::ParseVersionText(value);
            if (!parsed.has_value()) {
                error = "--protocol-version must be a version like 1.2";
                return std::nullopt;
            }
            options.transport_request.protocol_version = *parsed;
            options.transport_detail_explicit = true;
        } else if (key == "--transport-version") {
            const auto parsed = calmcar::xcp::tools::ParseVersionText(value);
            if (!parsed.has_value()) {
                error = "--transport-version must be a version like 1.4";
                return std::nullopt;
            }
            options.transport_request.transport_version = *parsed;
            options.transport_detail_explicit = true;
        } else if (key == "--preset") {
            if (value != "xcplite") {
                error = "--preset only supports xcplite";
                return std::nullopt;
            }
            options.transport_request.preset_xcplite = true;
            options.transport_cli_explicit = true;
            options.transport_detail_explicit = true;
        } else {
            error = "unknown option: " + std::string(key);
            return std::nullopt;
        }
    }
    if (options.mode == "daq" && options.interval_explicit) {
        error =
            "--interval-ms controls polling only and conflicts with --mode daq";
        return std::nullopt;
    }

    // ---- 传输层选择的收尾（B-T5 §8.1） ------------------------------------
    const bool host_given = !options.host.empty();
    const bool port_given = options.port != 0;
    // 1) preset 隐含 tcp：`--preset xcplite` 描述的是 XCPlite 的 TCP 部署事实。
    //    若调用方同行写了 `--transport udp`，交给解析层报冲突而不是在这里
    //    悄悄改掉用户的显式选择。
    if (options.transport_request.preset_xcplite && !transport_explicit) {
        options.transport_request.transport =
            calmcar::xcp::TransportKind::Tcp;
    }
    // 2) host/port 交给解析层成对校验：UDP 仍要求两者齐全（既有契约），
    //    TCP 允许两者都缺并在 A2L 中寻找 XCP_ON_TCP_IP 端点。
    if (host_given) {
        options.transport_request.host = options.host;
    }
    if (port_given) {
        options.transport_request.port = options.port;
    }
    // host/port 必须成对：这条检查原本只在 ResolveTransportSelection() 里，
    // 而嗅探发生在它之前——只给 --host 时嗅探会静默回落到 A2L 端点，先把
    // A2L 里的 ECU 连一遍才发现参数不全。前移到参数解析，保证"端点半成品"
    // 在发起任何连接之前就被拒绝；解析层保留同名检查作为纵深防御。
    if (host_given != port_given) {
        error = "--host 与 --port 必须成对出现（只给其中一个无法确定端点）";
        return std::nullopt;
    }
    if (options.a2l_path.empty() && !options.config_explicit) {
        error = "--a2l is required (or supply --config/-c)";
        return std::nullopt;
    }
    // 传输层类别是否由用户显式指定：`--transport`，或隐含 TCP 的
    // `--preset xcplite`。未显式指定时启动阶段才做双路嗅探（计划 §9.9）；
    // 同时这也是规则 9 放宽（UDP 可从 A2L 取端点）的判定依据。
    options.transport_request.transport_explicit =
        transport_explicit || options.transport_request.preset_xcplite;
    // 显式 `--transport tcp` 但没给 `--tcp-profile`：直接报"必须指定"等于
    // 要求用户先知道对端的帧布局，而这恰恰是可以试出来的。改为隐含
    // `--tcp-profile auto`（计划 §8.2 / §9.9），只嗅 TCP 候选。
    if (options.transport_request.transport ==
            calmcar::xcp::TransportKind::Tcp &&
        !options.transport_request.preset_xcplite &&
        !options.transport_request.tcp_profile.has_value() &&
        !options.transport_request.tcp_profile_auto &&
        !options.transport_request.tcp_profile_auto_legacy) {
        options.transport_request.tcp_profile_auto = true;
        std::cout << "提示: 未指定 --tcp-profile，按 TCP 帧布局候选逐个试连"
                     "（等效 --tcp-profile auto）。\n";
    }
    return options;
}

/**
 * @brief 把工程配置文件的内容按"文件提供缺省值、命令行覆盖"合并进 `Options`
 *
 * @details 优先级（计划 §4）：
 *          命令行 > 工程配置文件 > 内置缺省。
 *          逐项判断命令行是否**显式**给出（`*_explicit` 标记），只有未显式给出
 *          的字段才由文件填充。这样做的好处是：同一份配置文件配合不同的命令行
 *          参数可以临时改接口/改周期，而配置文件本身不被意外改写。
 *
 * @param options 已解析完命令行的选项，函数会就地合并
 * @param file 已解析并通过校验的工程配置文件
 * @return 合并过程中发现冲突时返回 false，并在 `error` 中给出中文原因
 */
bool MergeProjectFileIntoOptions(Options& options,
                                 const calmcar::xcp::tools::ProjectFile& file,
                                 std::string& error) {
    // ---- A2L 路径：命令行显式给出时必须以一致；否则直接用文件取值 ----------
    if (!options.a2l_path.empty() &&
        options.a2l_path != file.a2l_path) {
        error = "工程配置文件的 a2l_path 与命令行 --a2l 不一致：" +
                file.a2l_path + " vs " + options.a2l_path;
        return false;
    }
    options.a2l_path = file.a2l_path;

    // ---- 会话参数 ---------------------------------------------------------
    if (file.session.interval_ms.has_value() &&
        !options.interval_explicit) {
        options.interval = std::chrono::milliseconds(
            static_cast<std::chrono::milliseconds::rep>(
                *file.session.interval_ms));
        options.interval_explicit = true;
    }
    if (file.session.module.has_value() && !options.module_explicit) {
        options.module = *file.session.module;
        options.module_explicit = true;
    }
    if (!file.session.mode.empty() && !options.mode_explicit) {
        options.mode = file.session.mode;
        options.mode_explicit = true;
    }

    // ---- 传输层：命令行只要碰过传输层细节，就整体以命令行为准 --------------
    // 理由：`--transport tcp` 与文件里的 udp 混着来会产生自相矛盾的组合
    // （例如文件给了 tcp_profile 但命令行改成 udp），这类组合交给
    // ResolveTransportSelection() 报错不如在这里整体让位给命令行。
    if (!options.transport_cli_explicit &&
        !options.transport_detail_explicit) {
        calmcar::xcp::TransportSelectionRequest request;
        if (!calmcar::xcp::tools::ProjectConnectionToRequest(
                file.connection, request, error)) {
            return false;
        }
        options.transport_request = request;
        // 配置文件里的 `transport` 是**上次运行实际选中的结果**（可能来自
        // 嗅探），回放时不应再嗅探一遍：否则每次加载都要多花几秒试连，
        // 且可能连到与上次不同的传输层（计划 §10.3 第 5 条）。
        options.transport_request.transport_explicit = true;
        // 端点来源：文件明确写下 host/port 时才算"命令行显式给出"。
        options.host_explicit = request.host.has_value();
        options.port_explicit = request.port.has_value();
        if (request.host.has_value()) {
            options.host = *request.host;
        }
        if (request.port.has_value()) {
            options.port = *request.port;
        }
    }

    // ---- A2L 受控快照根目录：只在命令行没给时补 ---------------------------
    if (options.a2l_snapshot_root.empty() &&
        file.connection.a2l_snapshot_root.has_value()) {
        options.a2l_snapshot_root = *file.connection.a2l_snapshot_root;
    }
    return true;
}

std::string QualifiedName(const SymbolInfo& symbol) {
    return symbol.module_name + "::" + symbol.name;
}

std::string KindName(const SymbolInfo& symbol) {
    if (symbol.kind == SymbolKind::Measurement) return "MEASUREMENT";
    if (symbol.kind == SymbolKind::Structure) return "STRUCTURE";
    switch (symbol.characteristic_type) {
        case CharacteristicType::Value:
            return "CHARACTERISTIC/VALUE";
        case CharacteristicType::Curve:
            return "CHARACTERISTIC/CURVE";
        case CharacteristicType::Map:
            return "CHARACTERISTIC/MAP";
        case CharacteristicType::ValBlk:
            return "CHARACTERISTIC/VAL_BLK";
        case CharacteristicType::Ascii:
            return "CHARACTERISTIC/ASCII";
        default:
            return "CHARACTERISTIC";
    }
}

std::string FormatEvents(const std::vector<std::uint16_t>& events) {
    if (events.empty()) return "无";
    std::ostringstream out;
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (i != 0U) out << ',';
        out << events[i];
    }
    return out.str();
}

std::string PhysicalToString(const PhysicalValue& value) {
    return std::visit(
        [](const auto& item) {
            std::ostringstream out;
            if constexpr (std::is_same_v<std::decay_t<decltype(item)>,
                                         std::string>) {
                out << item;
            } else if constexpr (std::is_same_v<std::decay_t<decltype(item)>,
                                                bool>) {
                out << (item ? "true" : "false");
            } else {
                out << std::setprecision(12) << item;
            }
            return out.str();
        },
        value);
}

bool ParsePhysical(std::string_view text, PhysicalValue& value) {
    if (text.empty()) return false;
    const bool integer_syntax =
        text.find_first_of(".eE") == std::string_view::npos;
    if (integer_syntax) {
        if (text.front() == '-') {
            std::int64_t parsed = 0;
            const auto result =
                std::from_chars(text.data(), text.data() + text.size(), parsed);
            if (result.ec != std::errc{} ||
                result.ptr != text.data() + text.size())
                return false;
            value = parsed;
            return true;
        }
        std::uint64_t parsed = 0;
        const auto result =
            std::from_chars(text.data(), text.data() + text.size(), parsed);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
            return false;
        value = parsed;
        return true;
    }
    std::string copy(text);
    char* end = nullptr;
    const double parsed = std::strtod(copy.c_str(), &end);
    if (end == copy.c_str() || *end != '\0' || !std::isfinite(parsed))
        return false;
    value = parsed;
    return true;
}

struct ListedSymbol {
    SymbolInfo info;
};

/**
 * @brief ConversionKind → 设计 §4.2 的 kind 文本（Schema conversion.kind）。
 * @param kind A2L 归一化换算类别。
 * @return 类别名字符串；未知取值返回 "Unknown"。
 */
[[nodiscard]] std::string ConversionKindName(
    calmcar::xcp::a2l::ConversionKind kind) {
    using calmcar::xcp::a2l::ConversionKind;
    switch (kind) {
        case ConversionKind::Identical: return "Identical";
        case ConversionKind::Linear: return "Linear";
        case ConversionKind::RatFunc: return "RatFunc";
        case ConversionKind::TabIntp: return "TabIntp";
        case ConversionKind::TabNoIntp: return "TabNoIntp";
        case ConversionKind::TabVerb: return "TabVerb";
        case ConversionKind::FormulaUnsupported: return "FormulaUnsupported";
        case ConversionKind::None: return "None";
    }
    return "Unknown";
}

/**
 * @brief PhysicalValue → JSON（整型保持 int64/uint64 精度，不统一转 double）。
 * @param value 物理值 variant（int64/uint64/double/string/bool）。
 * @return 对应的 JSON 数字/字符串/布尔值。
 */
[[nodiscard]] nlohmann::json PhysicalValueToJson(const PhysicalValue& value) {
    return std::visit(
        [](const auto& item) -> nlohmann::json { return item; }, value);
}

/**
 * @brief ConversionInfo → 录制 Schema 的 conversion 对象（设计 §4.2）。
 * @param conversion A2L 换算描述。
 * @return JSON：compu_method/unit/kind + 按类别的 payload（系数/表格/公式）
 *         + limits（lower/upper 数组，可为空）。
 * @details 字段原样保留供离线重换算；payload 分支按 kind 选择，monostate
 *          （Identical/None）不产生 payload 键。
 */
[[nodiscard]] nlohmann::json ConversionToJson(
    const calmcar::xcp::a2l::ConversionInfo& conversion) {
    namespace a2l = calmcar::xcp::a2l;
    nlohmann::json result;
    result["compu_method"] = conversion.compu_method_name;
    result["unit"] = conversion.unit;
    result["kind"] = ConversionKindName(conversion.kind);
    if (const auto* linear =
            std::get_if<a2l::LinearCoefficients>(&conversion.payload)) {
        result["coefficients"] = {
            {"c", linear->c}, {"o", linear->o}, {"f", linear->f}};
    } else if (const auto* rational =
                   std::get_if<a2l::RatFuncCoefficients>(&conversion.payload)) {
        result["coefficients"] = {{"n1", rational->n1}, {"n2", rational->n2},
                                  {"n3", rational->n3}, {"d1", rational->d1},
                                  {"d2", rational->d2}, {"d3", rational->d3}};
    } else if (const auto* table =
                   std::get_if<std::vector<a2l::ConversionTableEntry>>(
                       &conversion.payload)) {
        nlohmann::json entries = nlohmann::json::array();
        for (const auto& entry : *table) {
            entries.push_back(nlohmann::json{
                {"input_min", entry.input_min},
                {"input_max", entry.input_max},
                {"numeric_output", entry.numeric_output},
                {"output", PhysicalValueToJson(entry.output)}});
        }
        result["table"] = std::move(entries);
    } else if (const auto* formula =
                   std::get_if<std::string>(&conversion.payload)) {
        result["formula"] = *formula;
    }
    result["limits"] = {{"lower", conversion.lower_limits},
                        {"upper", conversion.upper_limits}};
    return result;
}

/**
 * @brief MemorySegmentInfo → 录制 Schema 的 memory_segment 对象（设计 §4.2）。
 * @param segment A2L 内存段事实（含 XCP PAGE 声明）。
 * @return JSON 对象：段地址/大小/扩展/段号 + pages 数组（读写访问文本）。
 */
[[nodiscard]] nlohmann::json MemorySegmentToJson(
    const calmcar::xcp::a2l::MemorySegmentInfo& segment) {
    namespace a2l = calmcar::xcp::a2l;
    nlohmann::json result;
    result["module"] = segment.module_name;
    result["name"] = segment.name;
    result["address"] = segment.address;
    result["size"] = segment.size;
    result["address_extension"] = segment.address_extension;
    result["segment_number"] = segment.segment_number;
    result["page_count"] = segment.page_count;
    result["has_xcp_segment"] = segment.has_xcp_segment;
    nlohmann::json pages = nlohmann::json::array();
    for (const auto& page : segment.pages) {
        const char* write_access = "Unknown";
        switch (page.xcp_write_access) {
            case a2l::XcpPageWriteAccess::NotAllowed:
                write_access = "NotAllowed";
                break;
            case a2l::XcpPageWriteAccess::WithoutEcuOnly:
                write_access = "WithoutEcuOnly";
                break;
            case a2l::XcpPageWriteAccess::WithEcuOnly:
                write_access = "WithEcuOnly";
                break;
            case a2l::XcpPageWriteAccess::DontCare:
                write_access = "DontCare";
                break;
            case a2l::XcpPageWriteAccess::Unknown:
                break;
        }
        pages.push_back(nlohmann::json{
            {"number", page.number},
            {"ecu_access", page.ecu_access},
            {"xcp_read_access", page.xcp_read_access},
            {"xcp_write_access", write_access}});
    }
    result["pages"] = std::move(pages);
    return result;
}

class CliApp {
public:
    CliApp(const Options& options,
           const calmcar::xcp::a2l::IA2lDatabase& database,
           calmcar::xcp::IMeasurementDatabase& measurement_database,
           std::vector<calmcar::xcp::DaqEventExpectation> events,
           calmcar::xcp::tools::CalibrationPageFacts calibration_page_facts = {},
           const calmcar::xcp::a2l::A2lBridge* bridge = nullptr,
           const calmcar::xcp::TrustedA2lSnapshot* a2l_snapshot = nullptr)
        : options_(options),
          database_(database),
          measurement_database_(measurement_database),
          calibration_page_facts_(calibration_page_facts),
          events_(std::move(events)),
          bridge_(bridge),
          a2l_snapshot_(a2l_snapshot) {
        // 构造后处于 Disconnected，不发起任何 I/O（启动离线进界面）。
        controller_ =
            std::make_unique<calmcar::xcp::tools::ConnectionController>(
                options_, measurement_database_, *bridge_, a2l_snapshot_,
                [this](const std::string& text) { Say(text); },
                control_cancel_,
                [this](const std::string& text, bool control) {
                    return SubmitInternalCommand(text, control);
                });
    }

    ~CliApp() {
        StopWatch();
        if (controller_ != nullptr) controller_->Shutdown();
    }

    /**
     * @brief 创建四层 FTXUI 界面，后台线程串行执行 XCP 命令。
     */
    void Run() {
        using namespace ftxui;
        auto screen = ScreenInteractive::Fullscreen();
        screen_ = &screen;

        InputOption command_options;
        command_options.placeholder = "输入命令，help 查看帮助";
        command_options.on_enter = [this] {
            const std::string command = command_text_;
            std::istringstream input(command);
            std::string command_name;
            input >> command_name;
            const auto preview_revision =
                command_name == "find" ? std::optional<std::uint64_t>(
                                             preview_input_revision_.Capture())
                                       : std::nullopt;
            const bool accepted =
                SubmitCommand(command, std::nullopt, {}, preview_revision);
            static_cast<void>(command_history_.Commit(command_text_, accepted));
        };
        auto command_input = Input(&command_text_, command_options);

        InputOption search_options;
        search_options.placeholder = "搜索测量量/标量标定量；Enter 搜索";
        search_options.on_change = [this] {
            preview_input_revision_.MarkEdited();
        };
        search_options.on_enter = [this] {
            static_cast<void>(SubmitCommand(
                "find " + (preview_filter_.empty() ? "*" : preview_filter_),
                std::nullopt, {}, preview_input_revision_.Capture()));
        };
        auto search_input = Input(&preview_filter_, search_options);
        // 预览列表可能是 198k 行，FTXUI Menu 会为每一行构造元素，
        // 单帧耗时约 170 ms；改用只构造可视行的虚拟菜单。
        // 目录页 Enter 只打开详情弹窗：展开、单次读取与标定表单只在
        // 「观测名单」/「标定名单」视图进行。
        auto windowed_preview_menu =
            std::make_shared<calmcar::xcp::tools::WindowedMenu>(
                &preview_labels_, &preview_selected_,
                calmcar::xcp::tools::WindowedMenuOptions{
                    [this] { OpenPreviewDetails(); }});
        preview_menu_typed_ = windowed_preview_menu.get();
        ftxui::Component preview_menu = windowed_preview_menu;
        // 观测目录只留搜索框 + 列表两控件；"仅采样"职责由独立的观测名单视图承接。
        auto preview_view =
            Container::Vertical({search_input, preview_menu});

        // 观测名单视图：只列已加入观测集合的符号，是唯一保留展开与实时值的视图。
        auto windowed_watched_menu =
            std::make_shared<calmcar::xcp::tools::WindowedMenu>(
                &watched_labels_, &watched_selected_,
                calmcar::xcp::tools::WindowedMenuOptions{
                    [this] { ActivateWatchedRow(); }});
        watched_menu_typed_ = windowed_watched_menu.get();
        ftxui::Component watched_menu = windowed_watched_menu;
        auto watched_view = Container::Vertical({watched_menu});

        // 可标定目录与观测视图共享同一搜索框，但使用独立行模型与虚拟菜单。
        auto windowed_catalog_menu =
            std::make_shared<calmcar::xcp::tools::WindowedMenu>(
                &catalog_labels_, &catalog_selected_,
                calmcar::xcp::tools::WindowedMenuOptions{
                    [this] { OpenCatalogDetails(); }});
        catalog_menu_typed_ = windowed_catalog_menu.get();
        ftxui::Component catalog_menu = windowed_catalog_menu;
        auto catalog_view =
            Container::Vertical({search_input, catalog_menu});
        // 标定名单视图只读 `calibration_view_labels_`，不需要可聚焦的子组件。
        auto calibration_view =
            Renderer([this] { return RenderCalibrationPanel(); });
        // Container::Tab 只把事件分发给当前 Tab 里的子组件；切视图时
        // 聚焦必须落在该视图内部的组件上，否则按键（↑↓/Del/F6/F3）
        // 会留在旧视图而不生效。
        preview_view_component_ = preview_view;
        watched_view_component_ = watched_view;
        catalog_view_component_ = catalog_view;
        calibration_view_component_ = calibration_view;
        // 面板号：1=结果，2=日志；viewport_index = panel + 1 映射滚动窗口。
        auto result_view = Renderer([this] { return RenderPanel(1U); });
        auto log_view = Renderer([this] { return RenderPanel(2U); });
        auto view_content = Container::Tab(
            {preview_view, watched_view, catalog_view, calibration_view,
             result_view, log_view},
            &view_selected_);
        MenuOption view_options = MenuOption::Horizontal();
        // 鼠标点击/方向键切标签同样改写 view_selected_：把「按需重建 + 焦点
        // 移交」也挂到 on_change 上，避免只有 F2 路径刷新而进入视图看到旧快照。
        view_options.on_change = [this] { OnViewSelectionChanged(); };
        auto view_menu = Menu(&view_labels_, &view_selected_, view_options);
        view_menu_ = view_menu;
        preview_menu_focus_ = preview_menu;
        watched_menu_focus_ = watched_menu;
        catalog_menu_focus_ = catalog_menu;
        result_log_view_component_ = result_view;

        InputOption calibration_index_options;
        calibration_index_options.placeholder = "0基数组元素/曲线点索引";
        auto calibration_element_index_input =
            Input(&modal_element_index_text_, calibration_index_options);
        InputOption target_options;
        target_options.placeholder = "目标物理值（仅VALUE或单曲线点）";
        auto target_input = Input(&calibration_form_.target, target_options);
        auto calibration_read_button =
            Button("读回当前值", [this] { SubmitCalibrationRead(); });
        auto write_button =
            Button("申请写入…", [this] { SubmitCalibrationWrite(); });
        auto close_button =
            Button("返回预览", [this] { CloseVariableModal(); });
        auto close_calibration_button =
            Button("取消标定", [this] { CloseVariableModal(); });
        auto calibration_element_index_label =
            Renderer([] { return text("元素索引(0基)："); });
        auto calibration_element_index_control =
            Maybe(Container::Horizontal({calibration_element_index_label,
                                         calibration_element_index_input}),
                  [this] {
                      return !terminal_too_small_.load() &&
                             variable_modal_.Page() ==
                                 calmcar::xcp::tools::VariableModalPage::
                                     Calibration &&
                             modal_symbol_info_.has_value() &&
                             RequiresElementIndex(*modal_symbol_info_);
                  });
        auto target_label = Renderer([] { return text("目标值："); });
        auto target_control =
            Maybe(Container::Horizontal({target_label, target_input}), [this] {
                return calmcar::xcp::tools::CalibrationCommandPermitted(
                    terminal_too_small_.load(), variable_modal_.Page(),
                    modal_symbol_info_.has_value(),
                    ModalWriteUnsupportedReason());
            });
        auto calibration_read_control = Maybe(calibration_read_button, [this] {
            return calmcar::xcp::tools::CalibrationCommandPermitted(
                terminal_too_small_.load(), variable_modal_.Page(),
                modal_symbol_info_.has_value(), ModalReadUnsupportedReason());
        });
        auto write_control = Maybe(write_button, [this] {
            return calmcar::xcp::tools::CalibrationCommandPermitted(
                terminal_too_small_.load(), variable_modal_.Page(),
                modal_symbol_info_.has_value(), ModalWriteUnsupportedReason());
        });
        auto details_container = Container::Vertical({close_button});
        auto calibration_container =
            Container::Vertical({calibration_element_index_control,
                                 target_control, calibration_read_control,
                                 write_control, close_calibration_button});
        auto details_renderer = Renderer(details_container, [this,
                                                             close_button] {
            const auto layout = current_layout_;
            if (!modal_symbol_info_.has_value())
                return text("没有可显示的 A2L 元数据") | border;

            const auto& symbol = *modal_symbol_info_;
            const auto description =
                calmcar::xcp::tools::DescribeSymbolType(symbol);
            const auto read_reason =
                calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(symbol);
            const auto write_reason =
                calmcar::xcp::tools::SymbolStaticWriteUnsupportedReason(symbol);

            std::string dimensions = "标量";
            if (!symbol.dimensions.empty()) {
                dimensions.clear();
                for (const auto& dimension : symbol.dimensions) {
                    if (!dimensions.empty()) dimensions += " × ";
                    dimensions += std::to_string(dimension.extent);
                }
            }
            std::string axis = "固定轴：无";
            if (symbol.fixed_curve_axis.has_value()) {
                const auto& fixed_axis = *symbol.fixed_curve_axis;
                axis =
                    "固定轴：点数=" + std::to_string(fixed_axis.point_count) +
                    "，偏移=" + std::to_string(fixed_axis.offset) +
                    "，步长=" + std::to_string(fixed_axis.distance);
            }
            const std::string read_status = read_reason.empty()
                                                ? "通过静态布局策略"
                                                : "拒绝：" + read_reason;
            const std::string write_status =
                write_reason.empty()
                    ? "静态候选；实际写入仍须在独立标定流程检查活动页并确认"
                    : "拒绝：" + write_reason;
            const auto warning =
                layout.too_small
                    ? text("终端尺寸不足；确认操作已禁用。") | color(Color::Red)
                    : text(
                          "本页只显示 A2L 元数据与静态策略，不访问 ECU。"
                          "观测请返回预览列表；标定请返回预览列表按 F4。");

            return vbox(
                       {text("A2L 元数据 · " + QualifiedName(symbol) +
                             "    [Esc 返回]") |
                            bold | color(Color::Cyan),
                        separator(),
                        text("对象类别：" + KindName(symbol) + " | 基础类型：" +
                             description.base_type),
                        text("数据形态：" + description.data_shape +
                             " | 维度：" + dimensions + " | 单元素宽度：" +
                             description.element_width),
                        text("单位：" + symbol.conversion.unit),
                        text("XCP 地址：" + std::to_string(symbol.xcp_address) +
                             " | 地址扩展：" +
                             std::to_string(symbol.address_extension)),
                        text(axis), text("读取静态策略：" + read_status),
                        text("标定静态策略：" + write_status), warning,
                        close_button->Render()}) |
                   border |
                   size(WIDTH, LESS_THAN, std::max(1, layout.modal_width)) |
                   size(HEIGHT, LESS_THAN, std::max(1, layout.modal_height));
        });

        auto calibration_renderer = Renderer(
            calibration_container, [this, calibration_element_index_control,
                                    target_control, calibration_read_control,
                                    write_control, close_calibration_button] {
                const auto layout = current_layout_;
                if (!modal_symbol_info_.has_value())
                    return text("没有可标定的变量") | border;
                const auto& symbol = *modal_symbol_info_;
                const auto name = QualifiedName(symbol);
                const auto description =
                    calmcar::xcp::tools::DescribeSymbolType(symbol);
                const auto write_reason = ModalWriteUnsupportedReason();
                const auto read_reason = ModalReadUnsupportedReason();
                const auto write_status = write_reason.empty()
                                              ? "满足候选条件；仍需明确确认"
                                              : "拒绝：" + write_reason;
                // 标定表单的当前值/状态由工作线程在 output_mutex_ 保护下更新，
                // 渲染必须取快照，避免读到正在被改写的 std::string。
                std::string form_current;
                std::string form_status;
                std::string form_target;
                {
                    std::lock_guard lock(output_mutex_);
                    form_current = calibration_form_.current;
                    form_status = calibration_form_.status;
                    form_target = calibration_form_.target;
                }
                // 行数随状态变化：越界提示只在需要时插入，避免空白占位行。
                std::vector<Element> lines;
                lines.push_back(text("独立标定流程 · " + name +
                                     "    [Esc 返回]") |
                                bold | color(Color::Yellow));
                lines.push_back(separator());
                lines.push_back(text("类别：" + KindName(symbol) +
                                     " | 基础类型：" + description.base_type));
                lines.push_back(text("形态：" + description.data_shape +
                                     " | 单元素宽度：" +
                                     description.element_width));
                lines.push_back(text("当前值：" + form_current));
                lines.push_back(
                    text("允许范围：" +
                         calmcar::xcp::tools::CalibrationLimitText(symbol)));
                // 目标值一旦越出 A2L 限值就即时提示（B-15）：此前越界只会
                // 在按下「申请写入」后写进主界面面板，而模态窗口正遮住它。
                const auto limit_hint =
                    calmcar::xcp::tools::CalibrationTargetLimitHint(
                        symbol, form_target);
                if (!limit_hint.empty())
                    lines.push_back(text(limit_hint) | color(Color::Red));
                lines.push_back(text("状态：" + form_status) |
                                color(Color::Cyan));
                lines.push_back(
                    text("读取策略：" + (read_reason.empty()
                                             ? "可用"
                                             : "拒绝：" + read_reason)));
                lines.push_back(text("写入资格：" + write_status));
                // P2：把页判定依据显式写出来，避免"A2L 缺段页声明"被误读成"不可写"。
                const auto page_note = ModalCalibrationPageNote();
                if (!page_note.empty())
                    lines.push_back(text("页判定依据：" + page_note) |
                                    color(Color::GrayLight));
                lines.push_back(calibration_element_index_control->Render());
                lines.push_back(target_control->Render());
                lines.push_back(
                    hbox({calibration_read_control->Render(), text("  "),
                          write_control->Render(), text("  "),
                          close_calibration_button->Render()}));
                lines.push_back(
                    text("标定值只在确认页按 Y 后发送；N/Esc 取消。") |
                    color(Color::Yellow));
                return vbox(std::move(lines)) | border |
                       size(WIDTH, LESS_THAN, std::max(1, layout.modal_width)) |
                       size(HEIGHT, LESS_THAN,
                            std::max(1, layout.modal_height));
            });

        auto confirmation_renderer = Renderer([this] {
            const auto layout = current_layout_;
            return vbox({text("危险操作确认 · 默认取消") | bold |
                             color(Color::Yellow),
                         separator(), paragraph(confirmation_prompt_),
                         text("Y/y：明确确认；N/"
                              "n、Esc：取消；变量写入返回标定表单，命令确认返回"
                              "界面"
                              "。"),
                         text("Enter、其它按键及窗口过小都不会发送操作；F5取消"
                              "并停止。")}) |
                   border |
                   size(WIDTH, LESS_THAN, std::max(1, layout.modal_width)) |
                   size(HEIGHT, LESS_THAN, std::max(1, layout.modal_height));
        });
        auto modal_pages = Container::Tab(
            {details_renderer, calibration_renderer, confirmation_renderer},
            &modal_page_selected_);

        // 根组件按模式隔离事件，预览区的 Tab 不可抵达命令输入。
        auto preview_area = Container::Vertical({view_menu, view_content});
        auto root = Container::Tab({preview_area, command_input},
                                   input_mode_.Selector());
        preview_menu->TakeFocus();
        auto renderer = Renderer(root, [&] {
            // 性能观测：统计单帧「元素树构建 + 菜单条目生成」耗时。
            const PerfStopwatch frame_stopwatch;
            const auto terminal = Terminal::Size();
            current_layout_ = calmcar::xcp::tools::CalculateTuiLayout(
                terminal.dimx, terminal.dimy);
            const bool was_too_small =
                terminal_too_small_.exchange(current_layout_.too_small);
            if (current_layout_.too_small && !was_too_small && modal_visible_ &&
                variable_modal_.Page() ==
                    calmcar::xcp::tools::VariableModalPage::Confirmation) {
                if (confirmation_gate_.CancelBeforeDispatch()) {
                    Say("终端缩小至 80×24 以下，已在 Dispatch "
                        "前取消操作；没有发送。");
                } else {
                    Say("终端已缩小，但操作已越过 Dispatch "
                        "边界或已取消；在途请求无法撤回。");
                }
            }
            {
                std::lock_guard lock(output_mutex_);
                viewport_.SetPageSize(current_layout_.panel_rows);
            }
            std::size_t watched_count = 0;
            {
                std::lock_guard lock(watched_mutex_);
                watched_count = watched_.size();
            }
            const auto run_state = daq_running_.load()   ? "DAQ 运行中"
                                   : watching_.load()    ? "POLL 运行中"
                                   : worker_busy_.load() ? "操作中"
                                                         : "已停止";
            const auto mode_state =
                options_.mode == "daq"
                    ? "DAQ/自动布局"
                    : "POLL/目标 " + std::to_string(options_.interval.count()) +
                          " ms";
            const bool compact = current_layout_.compact;
            std::string help;
            if (modal_visible_ &&
                variable_modal_.Page() ==
                    calmcar::xcp::tools::VariableModalPage::Confirmation) {
                help = compact
                           ? "Y确认 | N/Esc取消返回 | F5取消并停止"
                           : "Y 确认 | N/Esc 取消后返回发起页 | F5 取消并停止";
            } else if (modal_visible_) {
                help = compact ? "Tab切换 | Esc关闭 | F5停止"
                               : "Tab 弹窗内切换 | Enter 激活 | Esc 关闭详情 | "
                                 "F5 停止";
            } else if (input_mode_.InCommandMode()) {
                help =
                    compact
                        ? "Enter执行 | ↑↓历史 | Esc预览 | F2视图 | F5停止"
                        : "Enter 执行 | ↑↓ 命令历史 | Esc 返回预览（保留草稿）"
                          " | F2 切换视图 | F5 停止 | quit 退出";
            } else if (view_selected_ == 3) {
                help = compact
                           ? "↑↓选择 | Enter/F4标定 | Del移出 | F6采样 | "
                             "F3详情 | F2视图"
                           : "↑↓ 选择 | Enter/F4 打开标定表单 | Del 移出标定"
                             "名单 | F6 切换观测 | F3 详情 | F2 切换视图";
            } else if (view_selected_ == 2) {
                help = compact
                           ? "Tab焦点 | Enter详情 | F6登记 | F3详情 | F7命令 | "
                             "F2视图"
                           : "Tab 目录内焦点 | Enter 只读详情 | F6 登记/取消登记 "
                             "| F3 只读详情 | F7 输入命令 | F2 切换视图";
            } else if (view_selected_ == 1) {
                help = compact
                           ? "↑↓选择 | Enter展开/读取 | F3详情 | F6/Del移出 | "
                             "F2视图"
                           : "↑↓ 选择 | Enter 展开/单次读取 | F3 只读详情 | "
                             "F6/Del 移出观测 | F2 切换视图";
            } else if (view_selected_ != 0) {
                help = compact ? "F2视图 | F7命令 | PgUp/Dn翻页 | F5停止"
                               : "F2 切换视图 | F7 输入命令 | PgUp/PgDn "
                                 "浏览 | F5 停止";
            } else if (preview_menu->Focused()) {
                help = compact
                           ? "Tab焦点 | Enter详情 | F6观测 | F7命令 | F2视图"
                           : "Tab 预览内焦点 | Enter 只读详情 | F6 切换观测成员 "
                             "| F7 输入命令 | F2 切换视图";
            } else if (search_input->Focused()) {
                help = compact ? "Tab焦点 | Enter搜索 | F7命令 | F5停止"
                               : "Tab 预览内焦点 | Enter 搜索A2L元数据 | "
                                 "F7 输入命令 | F5 停止";
            } else {
                help = compact ? "F2视图 | Tab焦点 | F7命令 | F5停止"
                               : "F2 切换视图 | Tab 在预览内切换焦点 | "
                                 "F7 输入命令 | F5 停止";
            }
            // 连接快捷键在任意非模态页面都可用（§8.2）。
            if (!modal_visible_) {
                help += compact ? " | F8启停 F9连 F10断"
                                : " | F8 观测启停 | F9 连接/重连 | F10 断开";
            }
            const auto dimensions =
                current_layout_.too_small
                    ? text("窗口不足 80×24：禁用详情、编辑和危险确认。") |
                          color(Color::Red)
                    : text("就绪");
            const auto path_separator = options_.a2l_path.find_last_of("/\\\\");
            const auto a2l_name =
                path_separator == std::string::npos
                    ? options_.a2l_path
                    : options_.a2l_path.substr(path_separator + 1U);
            const auto status_bar =
                vbox({hbox({text("XCP Master") | bold,
                            text("  |  " + controller_->StatusText() + "  |  " +
                                 mode_state + "  |  " + run_state)}),
                      hbox({text("A2L " + a2l_name),
                            // 列表行只显示变量名，模块归属必须在这里说明；
                            // 未指定 --module 时取候选集里首个模块名。
                            text("  |  MODULE " +
                                 (options_.module.empty() ? preview_module_name_
                                                          : options_.module)),
                            text("  |  观测 " +
                                 std::to_string(observation_symbol_count_) +
                                 " · 可标定 " +
                                 std::to_string(catalog_symbol_count_) +
                                 "  |  采样集合 " +
                                 std::to_string(watched_count))})});
            // 虚拟菜单需要每帧知道可视行数；窗口位置在此处提前算好，
            // 供状态行显示"第 a–b / N 行"（虚拟化后滚动条已无意义）。
            const std::size_t preview_visible_rows =
                std::max<std::size_t>(1U, current_layout_.preview_rows);
            if (preview_menu_typed_ != nullptr)
                preview_menu_typed_->SetVisibleRows(preview_visible_rows);
            const auto preview_window = calmcar::xcp::tools::ComputePreviewWindow(
                preview_labels_.size(),
                static_cast<std::size_t>(std::max(0, preview_selected_)),
                preview_visible_rows,
                preview_menu_typed_ == nullptr
                    ? 0U
                    : preview_menu_typed_->WindowFirstRow());
            std::string preview_window_text;
            if (preview_window.count > 0U) {
                preview_window_text =
                    "第 " + std::to_string(preview_window.first + 1U) + "–" +
                    std::to_string(preview_window.first + preview_window.count) +
                    " / " + std::to_string(preview_labels_.size()) + " 行";
            }
            const auto preview_panel =
                vbox({hbox({text("搜索："), search_input->Render()}),
                      text(preview_status_),
                      text(preview_window_text),
                      preview_menu->Render() | frame |
                          size(HEIGHT, LESS_THAN,
                               static_cast<int>(preview_visible_rows)) |
                          flex});
            // 可标定目录：共享搜索框，无范围页签，只读可写 CHARACTERISTIC。
            const auto catalog_visible_rows =
                std::max<std::size_t>(1U, current_layout_.preview_rows);
            if (catalog_menu_typed_ != nullptr)
                catalog_menu_typed_->SetVisibleRows(catalog_visible_rows);
            const auto catalog_window = calmcar::xcp::tools::ComputePreviewWindow(
                catalog_labels_.size(),
                static_cast<std::size_t>(std::max(0, catalog_selected_)),
                catalog_visible_rows,
                catalog_menu_typed_ == nullptr
                    ? 0U
                    : catalog_menu_typed_->WindowFirstRow());
            std::string catalog_window_text;
            if (catalog_window.count > 0U) {
                catalog_window_text =
                    "第 " +
                    std::to_string(catalog_window.first + 1U) + "–" +
                    std::to_string(catalog_window.first + catalog_window.count) +
                    " / " + std::to_string(catalog_labels_.size()) + " 行";
            }
            const auto catalog_panel =
                vbox({hbox({text("搜索："), search_input->Render()}),
                      text(catalog_status_),
                      text(catalog_window_text),
                      catalog_menu->Render() | frame |
                          size(HEIGHT, LESS_THAN,
                               static_cast<int>(catalog_visible_rows)) |
                          flex});
            // 观测名单：只列已加入观测集合的符号，无搜索框；行窗口与虚拟菜单
            // 的可视行数计算与目录/预览一致。
            const auto watched_visible_rows =
                std::max<std::size_t>(1U, current_layout_.preview_rows);
            if (watched_menu_typed_ != nullptr)
                watched_menu_typed_->SetVisibleRows(watched_visible_rows);
            const auto watched_window = calmcar::xcp::tools::ComputePreviewWindow(
                watched_labels_.size(),
                static_cast<std::size_t>(std::max(0, watched_selected_)),
                watched_visible_rows,
                watched_menu_typed_ == nullptr
                    ? 0U
                    : watched_menu_typed_->WindowFirstRow());
            std::string watched_window_text;
            if (watched_window.count > 0U) {
                watched_window_text =
                    "第 " + std::to_string(watched_window.first + 1U) + "–" +
                    std::to_string(watched_window.first + watched_window.count) +
                    " / " + std::to_string(watched_labels_.size()) + " 行";
            }
            const auto watched_panel =
                vbox({text(watched_status_),
                      text(watched_window_text),
                      watched_menu->Render() | frame |
                          size(HEIGHT, LESS_THAN,
                               static_cast<int>(watched_visible_rows)) |
                          flex});
            const auto main_panel =
                vbox({view_menu->Render(), separator(),
                      (view_selected_ == 0
                           ? preview_panel
                           : view_selected_ == 1
                                 ? watched_panel
                                 : view_selected_ == 2
                                       ? catalog_panel
                                       : view_content->Render()) |
                          flex});
            auto frame_element =
                vbox({status_bar, main_panel | flex, separator(),
                      hbox({text(input_mode_.InCommandMode()
                                     ? "命令 > "
                                     : "命令（按 F7 输入）> "),
                            command_input->Render()}),
                      hbox({dimensions, text("  |  "), text(help)})}) |
                border;
            // 性能观测：构建耗时超过阈值才逐帧记录，避免日志自身拖慢界面。
            NoteFrameRendered(frame_stopwatch.ElapsedMs(),
                              preview_symbols_.size(),
                              preview_labels_.size());
            return frame_element;
        });
        auto ui = Modal(renderer, modal_pages, &modal_visible_);
        ui = CatchEvent(ui, [this, command_input, search_input,
                             preview_menu, watched_menu, catalog_menu,
                             view_menu](Event event) {
            if (modal_visible_) {
                if (event == Event::F2 || event == Event::F3 ||
                    event == Event::F4 || event == Event::F6 ||
                    event == Event::F7 || event == Event::F8 ||
                    event == Event::F9 || event == Event::F10)
                    return true;
                if (event == Event::F5) {
                    if (variable_modal_.Page() ==
                        calmcar::xcp::tools::VariableModalPage::Confirmation) {
                        ResolveConfirmation(false);
                    }
                    SubmitCommand("stop");
                    return true;
                }
                if (event == Event::Escape) {
                    if (variable_modal_.Page() ==
                        calmcar::xcp::tools::VariableModalPage::Confirmation) {
                        ResolveConfirmation(false);
                        return true;
                    }
                    CloseVariableModal();
                    return true;
                }
                if (variable_modal_.Page() ==
                    calmcar::xcp::tools::VariableModalPage::Confirmation) {
                    if (event.is_character()) {
                        const auto decision =
                            calmcar::xcp::tools::ConfirmationDecision(
                                event.character());
                        if (decision.has_value()) {
                            ResolveConfirmation(*decision);
                            return true;
                        }
                    }
                    return true;
                }
                return false;
            }
            // 安全停止及模式切换优先于输入组件，且不会提交当前草稿。
            if (event == Event::F5) {
                SubmitCommand("stop");
                return true;
            }
            // 观测启停快捷键：任一采样在运行 → stop；否则 → watch（复用
            // StartWatch 的守卫与空名单提示）。
            if (event == Event::F8) {
                const auto action = calmcar::xcp::tools::ObservationToggleAction(
                    watching_.load(), daq_running_.load());
                SubmitCommand(action ==
                                      calmcar::xcp::tools::ObservationToggleCommand::Stop
                                  ? "stop"
                                  : "watch");
                return true;
            }
            // 连接生命周期快捷键（§8.2）：F9 连接/重连，F10 断开。
            if (event == Event::F9) {
                SubmitCommand(controller_->IsConnected() ? "reconnect"
                                                         : "connect");
                return true;
            }
            if (event == Event::F10) {
                SubmitCommand("disconnect");
                return true;
            }
            if (event == Event::F7) {
                input_mode_.EnterCommandMode();
                command_input->TakeFocus();
                return true;
            }
            if (event == Event::Escape) {
                if (input_mode_.InCommandMode()) {
                    input_mode_.LeaveCommandMode(view_selected_);
                    preview_menu->TakeFocus();
                }
                return true;
            }
            // 标定名单视图（视图 3）是独立列表：↑↓ 选择，Enter/F4 打开标定表单，
            // Del 移出名单，F6 切换采样，F3 只读详情。
            if (!input_mode_.InCommandMode() && view_selected_ == 3) {
                if (event == Event::ArrowUp || event == Event::ArrowDown) {
                    std::lock_guard lock(output_mutex_);
                    const int row_count =
                        static_cast<int>(calibration_view_rows_.size());
                    const int delta = event == Event::ArrowUp ? -1 : 1;
                    calibration_view_selected_ =
                        calmcar::xcp::tools::ClampCalibrationSelection(
                            calibration_view_selected_ + delta,
                            static_cast<std::size_t>(row_count));
                    return true;
                }
                if (event == Event::F4 || event == Event::Return) {
                    ActivateCalibrationViewRow();
                    return true;
                }
                if (event == Event::Delete || event == Event::Backspace) {
                    RemoveCalibrationViewRow();
                    return true;
                }
                if (event == Event::F6) {
                    ToggleCalibrationViewWatch();
                    return true;
                }
                if (event == Event::F3) {
                    OpenCalibrationViewDetails();
                    return true;
                }
            }
            // 观测目录（视图 0）：Enter/F3 只读详情（Enter 由菜单 on_enter
            // 承接），F6 切换观测选中，F4 只提示标定入口在标定名单。
            if (input_mode_.AllowsVariableListAction(view_selected_,
                                                      preview_menu->Focused()) &&
                view_selected_ == 0) {
                if (event == Event::F6) {
                    TogglePreviewWatch();
                    return true;
                }
                if (event == Event::F4) {
                    Say("标定请在可标定目录按 F6 登记后，到标定名单按 "
                        "Enter/F4 打开标定表单。");
                    return true;
                }
                if (event == Event::F3) {
                    OpenPreviewDetails();
                    return true;
                }
            }
            // 可标定目录（视图 2）：Enter/F3 只读详情（Enter 由菜单 on_enter
            // 承接），F6 在标定名单中登记/取消登记，F4 只提示标定入口。
            if (input_mode_.AllowsVariableListAction(view_selected_,
                                                      catalog_menu->Focused()) &&
                view_selected_ == 2) {
                if (event == Event::F6) {
                    ToggleCatalogRegistration();
                    return true;
                }
                if (event == Event::F4) {
                    Say("标定表单请在「标定名单」打开：可标定目录按 F6 登记后，"
                        "切到标定名单按 Enter/F4。");
                    return true;
                }
                if (event == Event::F3) {
                    OpenCatalogDetails();
                    return true;
                }
            }
            // 观测名单（视图 1）：Enter 展开/单次读取由虚拟菜单 on_enter 承接；
            // F3 只读详情；F6/Del 移出观测集合（DAQ 运行期由 Remove 内部拒绝）。
            if (input_mode_.AllowsVariableListAction(view_selected_,
                                                      watched_menu->Focused()) &&
                view_selected_ == 1) {
                if (event == Event::F6 || event == Event::Delete ||
                    event == Event::Backspace) {
                    RemoveWatchedRow();
                    return true;
                }
                if (event == Event::F3) {
                    OpenWatchedDetails();
                    return true;
                }
            }
            // 观测名单只有一个可聚焦控件（列表）：Tab 保持列表焦点，不跨入命令框。
            if (!input_mode_.InCommandMode() && view_selected_ == 1 &&
                (event == Event::Tab || event == Event::TabReverse)) {
                watched_menu->TakeFocus();
                return true;
            }
            // 可标定目录两控件环路：搜索框 <-> 列表，不跨入命令框。
            if (!input_mode_.InCommandMode() && view_selected_ == 2 &&
                (event == Event::Tab || event == Event::TabReverse)) {
                using calmcar::xcp::tools::CatalogFocusTarget;
                auto current = CatalogFocusTarget::List;
                if (search_input->Focused())
                    current = CatalogFocusTarget::Search;
                else if (!catalog_menu->Focused()) {
                    catalog_menu->TakeFocus();
                    return true;
                }
                const auto next = calmcar::xcp::tools::NextCatalogFocusTarget(
                    current, event == Event::TabReverse);
                switch (next) {
                    case CatalogFocusTarget::Search:
                        search_input->TakeFocus();
                        break;
                    case CatalogFocusTarget::List:
                        catalog_menu->TakeFocus();
                        break;
                }
                return true;
            }
            // 菜单自身会消费 Tab，因此由顶层显式实现预览两控件环路。
            if (!input_mode_.InCommandMode() && view_selected_ == 0 &&
                (event == Event::Tab || event == Event::TabReverse)) {
                using calmcar::xcp::tools::PreviewFocusTarget;
                auto current = PreviewFocusTarget::List;
                if (search_input->Focused())
                    current = PreviewFocusTarget::Search;
                else if (!preview_menu->Focused()) {
                    preview_menu->TakeFocus();
                    return true;
                }
                const auto next = calmcar::xcp::tools::NextPreviewFocusTarget(
                    current, event == Event::TabReverse);
                switch (next) {
                    case PreviewFocusTarget::Search:
                        search_input->TakeFocus();
                        break;
                    case PreviewFocusTarget::List:
                        preview_menu->TakeFocus();
                        break;
                }
                return true;
            }
            if (event == Event::PageUp || event == Event::PageDown) {
                if (view_selected_ == 0) return true;
                if (view_selected_ == 1) {
                    std::lock_guard lock(output_mutex_);
                    const auto step =
                        static_cast<int>(std::max<std::size_t>(
                            1U, current_layout_.preview_rows));
                    const int row_count =
                        static_cast<int>(watched_labels_.size());
                    const int target =
                        watched_selected_ +
                        (event == Event::PageUp ? -step : step);
                    watched_selected_ =
                        calmcar::xcp::tools::ClampCalibrationSelection(
                            target, static_cast<std::size_t>(row_count));
                    return true;
                }
                if (view_selected_ == 2) {
                    std::lock_guard lock(output_mutex_);
                    const auto step =
                        static_cast<int>(std::max<std::size_t>(
                            1U, current_layout_.preview_rows));
                    const int row_count =
                        static_cast<int>(catalog_labels_.size());
                    const int target =
                        catalog_selected_ +
                        (event == Event::PageUp ? -step : step);
                    catalog_selected_ =
                        calmcar::xcp::tools::ClampCalibrationSelection(
                            target, static_cast<std::size_t>(row_count));
                    return true;
                }
                if (view_selected_ == 3) {
                    std::lock_guard lock(output_mutex_);
                    const auto step =
                        static_cast<int>(std::max<std::size_t>(
                            1U, current_layout_.preview_rows));
                    const int row_count =
                        static_cast<int>(calibration_view_rows_.size());
                    const int target =
                        calibration_view_selected_ +
                        (event == Event::PageUp ? -step : step);
                    calibration_view_selected_ =
                        calmcar::xcp::tools::ClampCalibrationSelection(
                            target, static_cast<std::size_t>(row_count));
                    return true;
                }
                std::lock_guard lock(output_mutex_);
                // 面板号与视图号错开：视图 4=结果 / 5=日志，面板 1 / 2。
                const auto view =
                    static_cast<std::size_t>(view_selected_) - 3U;
                const auto total =
                    view_selected_ == 4
                        ? (listing_active_ ? listing_rows_.size()
                                           : result_lines_.Size())
                        : log_lines_.Size();
                if (event == Event::PageUp)
                    viewport_.PageUp(view, total);
                else
                    viewport_.PageDown(view, total);
                return true;
            }
            if (input_mode_.InCommandMode() && command_input->Focused() &&
                event == Event::ArrowUp) {
                if (auto previous = command_history_.Previous(command_text_))
                    command_text_ = std::move(*previous);
                return true;
            }
            if (input_mode_.InCommandMode() && command_input->Focused() &&
                event == Event::ArrowDown) {
                if (auto next = command_history_.Next())
                    command_text_ = std::move(*next);
                return true;
            }
            if (event == Event::F2) {
                view_selected_ = calmcar::xcp::tools::NextViewIndex(
                    view_selected_, view_labels_.size());
                OnViewSelectionChanged();
                return true;
            }
            return false;
        });

        worker_stop_.store(false);
        command_worker_ = std::thread([this] { CommandLoop(); });
        SubmitCommand("find *", std::nullopt, {},
                      preview_input_revision_.Capture());
        screen_->Loop(ui);
        worker_stop_.store(true);
        command_cv_.notify_all();
        confirmation_gate_.Cancel();
        if (command_worker_.joinable()) command_worker_.join();
        StopWatch();
        screen_ = nullptr;
    }

    /**
     * @brief 用工程配置文件里的观测/标定清单预置内存集合（不读写 ECU）
     * @param observe 观测清单（`模块::名字`）
     * @param calibrate 标定清单（`模块::名字`）
     * @details 计划 §6：逐项用 `Find()` 校验，并给出三类结果
     *          - 通过资格检查：登记进 `watched_` / `calibrate_names_`；
     *          - 找不到：记为警告；
     *          - 不满足资格：记为警告并附原因。
     *          观测项**只登记不自动 watch**：启动即开始采样会让现场失去
     *          "先看清再动手"的机会，且 DAQ 模式下自动开采样会立刻占用
     *          事件通道。用户按 watch 才开始。
     * @return 逐条诊断文本（供启动日志展示）
     */
    std::vector<std::string> PreloadFromProjectFile(
        const std::vector<std::string>& observe,
        const std::vector<std::string>& calibrate) {
        std::vector<std::string> notes;
        std::size_t observe_accepted = 0;
        for (const auto& name : observe) {
            auto found = database_.Find(name);
            if (!found.HasValue()) {
                notes.push_back("观测清单中的 " + name + " 未在 A2L 中找到，已跳过。");
                continue;
            }
            const auto reason = ObservationUnsupportedReason(found.Value());
            if (!reason.empty()) {
                notes.push_back("观测清单中的 " + name + " 不可观测（" + reason +
                                "），已跳过。");
                continue;
            }
            ++observe_accepted;
            const auto canonical = QualifiedName(found.Value());
            std::lock_guard lock(watched_mutex_);
            if (std::find(watched_.begin(), watched_.end(), canonical) ==
                watched_.end()) {
                watched_.push_back(canonical);
            }
        }
        std::size_t calibrate_added = 0;
        std::size_t calibrate_accepted = 0;
        for (const auto& name : calibrate) {
            auto found = database_.Find(name);
            if (!found.HasValue()) {
                notes.push_back("标定清单中的 " + name + " 未在 A2L 中找到，已跳过。");
                continue;
            }
            const auto reason =
                calmcar::xcp::tools::SymbolWriteUnsupportedReason(found.Value());
            if (!reason.empty()) {
                notes.push_back("标定清单中的 " + name + " 不可标定（" + reason +
                                "），已跳过。");
                continue;
            }
            ++calibrate_accepted;
            const auto canonical = QualifiedName(found.Value());
            std::lock_guard lock(calibrate_mutex_);
            if (std::find(calibrate_names_.begin(), calibrate_names_.end(),
                          canonical) == calibrate_names_.end()) {
                calibrate_names_.push_back(canonical);
                ++calibrate_added;
            }
        }
        // 预置发生在 `Run()` 之前，此时还没有界面；但视图数据与名单必须
        // 同步，否则第一帧里「标定」页仍是空名单（本轮报障的直接现象）。
        if (calibrate_added > 0) {
            RebuildCalibrationView();
            RebuildCatalogLabels();
        }
        // 汇总一行，便于对照文件内容判断是哪一步丢的：
        // 文件里有 N 项 -> A2L 命中并准入 M 项 -> 实际加入名单 K 项。
        notes.push_back("观测清单 " + std::to_string(observe.size()) +
                        " 项（有效 " + std::to_string(observe_accepted) +
                        "），标定清单 " + std::to_string(calibrate.size()) +
                        " 项（有效 " + std::to_string(calibrate_accepted) +
                        "，新加入 " + std::to_string(calibrate_added) + "）");
        return notes;
    }

private:
    /**
     * @brief 渲染「标定」视图：只列出已登记的标定名单。
     * @return 菜单 + 空名单提示 + 行号摘要的纵向布局。
     * @details 只读 `calibration_view_labels_`，不做任何名单扫描；名单变化由
     *          `RebuildCalibrationView()` 负责，因此本函数在每帧渲染里很便宜。
     */
    ftxui::Element RenderCalibrationPanel() {
        using namespace ftxui;
        std::lock_guard lock(output_mutex_);
        const std::size_t visible_rows =
            std::max<std::size_t>(1U, current_layout_.preview_rows);
        Elements rows;
        rows.push_back(text("标定对象（仅登记，不写入 ECU）：") | bold);
        if (calibration_view_rows_.empty()) {
            for (const auto& label : calibration_view_labels_)
                rows.push_back(text(label));
            rows.push_back(
                text("F2 切换视图 | Del 移出名单 | calmark <name> 登记"));
            return vbox(std::move(rows)) | frame;
        }
        const auto window = calmcar::xcp::tools::ComputePreviewWindow(
            calibration_view_labels_.size(),
            static_cast<std::size_t>(std::max(0, calibration_view_selected_)),
            visible_rows, 0U);
        for (std::size_t index = window.first;
             index < window.first + window.count &&
             index < calibration_view_labels_.size();
             ++index) {
            const bool selected =
                static_cast<int>(index) == calibration_view_selected_;
            auto row = text(calibration_view_labels_[index]);
            rows.push_back(selected ? (row | inverted) : row);
        }
        rows.push_back(text("第 " + std::to_string(window.first + 1U) + "–" +
                            std::to_string(window.first + window.count) +
                            " / " +
                            std::to_string(calibration_view_labels_.size()) +
                            " 项 | PgUp/PgDn 翻页"));
        return vbox(std::move(rows)) | frame;
    }

    /** @brief 按当前尺寸渲染结果或日志分页，调用期间保护共享缓冲。 */
    ftxui::Element RenderPanel(std::size_t panel) {
        using namespace ftxui;
        std::lock_guard lock(output_mutex_);
        // 滚动窗口 0 留给变量预览，1 留给标定视图，因此面板号 +1 即视图号。
        const auto viewport_index = panel + 1U;
        const auto& source =
            panel == 1U
                ? (listing_active_ ? listing_rows_ : result_lines_.Lines())
                : log_lines_.Lines();
        viewport_.SetPageSize(current_layout_.panel_rows);
        const auto start = viewport_.Start(viewport_index, source.size());
        const auto end =
            std::min(source.size(), start + current_layout_.panel_rows);
        Elements rows;
        for (auto index = start; index < end; ++index)
            rows.push_back(text(source[index]));
        if (rows.empty()) rows.push_back(text("暂无内容"));
        rows.push_back(
            text("显示 " + std::to_string(source.empty() ? 0U : start + 1U) +
                 "-" + std::to_string(end) + "/" +
                 std::to_string(source.size()) + " | PgUp/PgDn 翻页"));
        return vbox(std::move(rows)) | vscroll_indicator | frame;
    }

    /**
     * @brief 构造变量表格中的名称、最新值、采样状态及写入资格摘要。
     * @param symbol A2L 符号。
     * @param sample 该符号最新的观测快照。
     * @param watched 是否已加入周期采样集合。
     * @return 单行摘要文本。
     * @details 列宽预算：名称只显示变量名（模块名由表头「A2L <module>」统一
     *          说明，逐行重复 `module::` 前缀在 198k 候选下纯属浪费）；类型
     *          用缩写；拒绝原因不再内联——那些是 30~60 字符的长文本，几乎
     *          每行都会把终端撑爆，完整原因改由详情弹窗（F3）与 `read` 命令
     *          返回的诊断给出。采样状态与「可标定」标记保留：前者决定要不要
     *          按 F6，后者决定能不能按 F4，都是功能必需信息。
     */
    std::string FormatPreviewLabel(
        const SymbolInfo& symbol,
        const std::optional<calmcar::xcp::tools::ObservationSnapshot>& sample,
        bool watched) const {
        const std::string type_label =
            calmcar::xcp::tools::FormatSymbolTypeLabel(symbol, KindName(symbol),
                                                       current_layout_.compact);
        // 顺序：名称 | 值 | 状态标记。名称最长，优先占左侧可视区。
        std::string label = symbol.name + " | ";
        if (sample.has_value() && sample->has_value) {
            if (sample->is_array) {
                label += "[" + std::to_string(sample->array_values.size()) +
                         " elements]";
            } else {
                label += sample->value;
            }
            if (!symbol.conversion.unit.empty())
                label += " " + symbol.conversion.unit;
            if (sample->stale) label += "（旧值）";
            if (sample->stopped) label += "（已停止）";
        } else {
            label += sample.has_value() && !sample->status.empty()
                         ? sample->status
                         : "—";
        }
        // 采样与标定资格各用 2 字标记，宽度固定，便于肉眼扫列。
        // 两个标记各自给出独立的后缀（" 采" / " 标定"），因此「采」出现在
        // 采样且可标定的行上时不会被误读成「采标」。
        label += watched ? " 采" : "";
        if (symbol.kind != SymbolKind::Measurement &&
            calmcar::xcp::tools::SymbolWriteUnsupportedReason(symbol).empty()) {
            label += " 标定";
        }
        // 类型放行尾：终端变窄时被裁掉的是类型而不是名称与数值。
        label += " | " + type_label;
        return label;
    }

    /** @brief 格式化展开的标量观测子行。 */
    std::string FormatExpandedScalarValue(
        const SymbolInfo& symbol,
        const calmcar::xcp::tools::ObservationSnapshot& sample) const {
        std::string label = "  └ 值：" + sample.value;
        if (!symbol.conversion.unit.empty())
            label += " " + symbol.conversion.unit;
        if (!sample.timestamp.empty()) label += " | " + sample.timestamp;
        if (sample.stale || sample.stopped) label += " | 旧样本";
        return label;
    }

    /** @brief 格式化展开的数组元素子行。 */
    std::string FormatExpandedArrayValue(const SymbolInfo& symbol,
                                         std::size_t index,
                                         const std::string& value,
                                         bool stale) const {
        std::string label = "  └ [" + std::to_string(index) + "] = " + value;
        if (!symbol.conversion.unit.empty())
            label += " " + symbol.conversion.unit;
        if (stale) label += " | 旧样本";
        return label;
    }

    /**
     * @brief 按行类型格式化一行预览文本。
     * @param row 行布局描述（父行/子行/占位行/读取动作行）。
     * @param symbol 该行所属 A2L 符号；为空表示候选已失效。
     * @param sample 该符号最新的观测样本快照。
     * @param watched 该符号是否已加入采样集合。
     * @param read_reason 一次性读取的拒绝原因，空表示可读。
     * @return 该行显示文本。
     * @note 整表重建与增量刷新共用本函数，保证两条路径的文本完全一致；
     *       调用方必须已经持有 output_mutex_ 与 watched_mutex_。
     */
    std::string FormatPreviewRowLabel(
        const PreviewRow& row, const SymbolInfo* symbol,
        const std::optional<calmcar::xcp::tools::ObservationSnapshot>& sample,
        bool watched, const std::string& read_reason) const {
        if (symbol == nullptr)
            return row.symbol_name + " | A2L候选已失效（Del 清理）";
        if (!row.is_child) return FormatPreviewLabel(*symbol, sample, watched);
        if (row.is_read_action)
            return "  └ [单次读取] 按 Enter 读取完整变量（不加入观测）";
        if (row.is_placeholder) {
            std::string status;
            if (sample.has_value() && !sample->status.empty()) {
                status = sample->status;
            } else if (watched && watching_.load()) {
                status = "等待首次完整样本";
            } else if (!read_reason.empty()) {
                status = "读取不可用: " + read_reason;
            } else if (watched) {
                status = "观测已停止；尚无样本";
            } else {
                status = "尚无样本";
            }
            return "  └ " + status;
        }
        if (row.element_index.has_value() && sample.has_value() &&
            sample->has_value && sample->is_array &&
            *row.element_index < sample->array_values.size()) {
            return FormatExpandedArrayValue(
                *symbol, static_cast<std::size_t>(*row.element_index),
                sample->array_values[*row.element_index],
                sample->stale || sample->stopped);
        }
        if (sample.has_value() && sample->has_value && !sample->is_array)
            return FormatExpandedScalarValue(*symbol, *sample);
        return "  └ 尚无可显示的完整样本";
    }

    /**
     * @brief 视图切换后的统一处理：按需重建视图行数据并移交焦点。
     * @details F2 循环切换与鼠标点击视图标签两条路径都走这里（标签 Menu 的
     *          on_change 也挂到本函数）。只有 ViewNeedsRebuildOnEnter 为真的
     *          视图才重建，避免进入名单/目录时看到旧快照。
     * @note 必须在主线程（事件循环）上调用。
     */
    void OnViewSelectionChanged() {
        if (calmcar::xcp::tools::ViewNeedsRebuildOnEnter(view_selected_)) {
            if (view_selected_ == 3) RebuildCalibrationView();
            if (view_selected_ == 2) RebuildCatalogLabels();
            if (view_selected_ == 1) RebuildWatchedLabels();
        }
        if (!input_mode_.InCommandMode()) TakeFocusForView();
    }

    /** @brief 在界面线程重建父行/动作行/数据行并保留行身份。 */
    /**
     * @brief 重建「标定」视图的行数据与菜单文本。
     * @details 只在进入视图、登记、移出名单以及后台观测到达时调用，不进入
     *          每帧渲染路径。A2L 中已找不到的符号仍保留在名单里，但标记为
     *          `symbol_valid = false`，让用户知道该用 Del 清理。
     *          锁序与 `RebuildPreviewLabels()` 一致：
     *          `output_mutex_` → `calibrate_mutex_`。
     */
    /**
     * @brief 把键盘聚焦交给当前选中的视图。
     * @details 预览视图交给展示列表；命令结果/日志交给滚动面板；标定视图
     *          内部只有 Renderer，没有可聚焦子组件，在视图层级聚焦。
     *          不能一律聚焦顶层标签栏：`Container::Tab` 不会把事件发给
     *          标签栏之外的组件。
     * @note 必须在主线程（事件循环）上调用。
     */
    void TakeFocusForView() {
        if (!view_menu_) return;
        switch (view_selected_) {
            case 0:
                if (preview_menu_focus_) preview_menu_focus_->TakeFocus();
                else view_menu_->TakeFocus();
                break;
            case 1:
                if (watched_menu_focus_) watched_menu_focus_->TakeFocus();
                else view_menu_->TakeFocus();
                break;
            case 2:
                if (catalog_menu_focus_) catalog_menu_focus_->TakeFocus();
                else view_menu_->TakeFocus();
                break;
            case 3:
                if (calibration_view_component_)
                    calibration_view_component_->TakeFocus();
                else view_menu_->TakeFocus();
                break;
            case 4:
            case 5:
                if (result_log_view_component_)
                    result_log_view_component_->TakeFocus();
                else view_menu_->TakeFocus();
                break;
            default:
                view_menu_->TakeFocus();
                break;
        }
    }

    void RebuildCalibrationView() {
        std::vector<calmcar::xcp::tools::CalibrationViewRow> rows;
        {
            std::lock_guard lock(output_mutex_);
            std::lock_guard calibrate_lock(calibrate_mutex_);
            rows.reserve(calibrate_names_.size());
            for (const auto& name : calibrate_names_) {
                calmcar::xcp::tools::CalibrationViewRow row;
                row.name = name;
                const auto symbol = database_.Find(name);
                if (symbol.HasValue()) {
                    const auto& info = symbol.Value();
                    calmcar::xcp::tools::FillCalibrationViewRowFromSymbol(
                        info, KindName(info), row);
                }
                if (const auto sample = observation_model_.Find(name);
                    sample.has_value())
                    row.sample = *sample;
                rows.push_back(std::move(row));
            }
            calibration_view_rows_ = std::move(rows);
            calibration_view_labels_ =
                calmcar::xcp::tools::BuildCalibrationViewLabels(
                    calibration_view_rows_, *calibration_view_formatter_,
                    current_layout_.compact);
            calibration_view_selected_ =
                calmcar::xcp::tools::ClampCalibrationSelection(
                    calibration_view_selected_, calibration_view_rows_.size());
        }
        // 工程配置预置发生在界面创建之前，`screen_` 仍为空；此时只准备
        // 数据，不发重绘事件。
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /**
     * @brief 请求在 UI 线程重建标定相关的两个视图：可标定目录（视图 2）与标定列表（视图 3）。
     * @details `calmark`/`calunmark` 命令在命令 worker 线程执行，而目录行容器
     *          catalog_labels_、标定视图行数据与名单都只由 UI 线程读写；因此经
     *          screen_->Post 把两个重建排进 UI 线程的同一轮事件顺序执行，与 F6/F7
     *          的 UI 线程路径共用同一段重建代码，也避免两视图出现中间不一致帧。
     *          screen_ 为空（尚未进入 Run，如工程配置预置阶段）时同步重建。
     * @note 修复 B1（蓝军评审）：此前 calmark/calunmark 在 worker 线程直接调用
     *       RebuildCatalogLabels()，与 UI 线程对 catalog_labels_ 的渲染读、
     *       current_layout_ 的写构成数据竞争（TSan 实证）。收敛到 UI 线程后，
     *       目录重建的全部调用点均在 UI 线程，竞争消除。
     */
    void RequestCalibrationViewRefresh() {
        if (screen_ == nullptr) {
            RebuildCatalogLabels();
            RebuildCalibrationView();
            return;
        }
        screen_->Post(ftxui::Closure([this] {
            RebuildCatalogLabels();
            RebuildCalibrationView();
        }));
    }

    /** @brief 标定视图里对选中行按 Enter/F4：打开标定表单。 */
    void ActivateCalibrationViewRow() {
        const auto name = SelectedCalibrationViewName();
        if (name.empty()) return;
        OpenCalibrationFor(name);
    }

    /**
     * @brief 把标定视图的选中行移出名单。
     * @details 刻意不复用 `CalibrationUnmark()`：后者要先在 A2L 里找到符号，
     *          而失效行正是最需要清理的，必须能直接按名字删除。
     */
    void RemoveCalibrationViewRow() {
        const auto name = SelectedCalibrationViewName();
        if (name.empty()) return;
        bool removed = false;
        {
            std::lock_guard lock(calibrate_mutex_);
            const auto removed_count = std::erase(calibrate_names_, name);
            removed = removed_count > 0U;
        }
        if (!removed) {
            Say("该变量不在标定名单: " + name);
            return;
        }
        Say("已移出标定名单: " + name);
        RebuildCalibrationView();
        RebuildCatalogLabels();
    }

    /** @brief 标定视图里 F6：把该符号加入/移出周期采样集合。 */
    void ToggleCalibrationViewWatch() {
        const auto name = SelectedCalibrationViewName();
        if (name.empty()) return;
        const auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("A2L 中已找不到 " + name + "，无法加入采样。");
            return;
        }
        const auto canonical = QualifiedName(found.Value());
        bool watched = false;
        {
            std::lock_guard lock(watched_mutex_);
            watched = std::find(watched_.begin(), watched_.end(), canonical) !=
                      watched_.end();
        }
        if (watched)
            Remove(canonical);
        else
            Add(canonical);
        RebuildCalibrationView();
    }

    /** @brief 标定视图里 F3：打开只读详情。 */
    void OpenCalibrationViewDetails() {
        const auto name = SelectedCalibrationViewName();
        if (name.empty()) return;
        OpenDetailsFor(name);
    }

    /** @brief 取标定视图当前选中行的规范名；列表为空时返回空串。 */
    [[nodiscard]] std::string SelectedCalibrationViewName() const {
        if (terminal_too_small_.load() || calibration_view_selected_ < 0 ||
            static_cast<std::size_t>(calibration_view_selected_) >=
                calibration_view_rows_.size())
            return {};
        return calibration_view_rows_[static_cast<std::size_t>(
                                          calibration_view_selected_)]
            .name;
    }

    /**
     * @brief 重建「观测目录」概览行：只列父行，不显示实时值也不展开。
     * @details 目录行格式为 `名称 | 采 | 类型短标签`；样本到达不会让本表
     *          变化，因此增量刷新只更新观测名单。锁序与观测名单一致：
     *          output_mutex_ → watched_mutex_。
     */
    void RebuildPreviewLabels() {
        // 性能观测：整表重建是 O(候选数) 的热路径，耗时直接决定界面响应。
        const PerfStopwatch stopwatch;
        const auto old_selected_row =
            preview_selected_ >= 0 &&
                    static_cast<std::size_t>(preview_selected_) <
                        preview_rows_.size()
                ? preview_rows_[preview_selected_]
                : PreviewRow{};
        const auto old_selected_index = preview_selected_;
        preview_labels_.clear();
        preview_visible_names_.clear();
        preview_visible_index_.clear();
        preview_rows_.clear();
        observation_symbol_count_ = 0;
        std::vector<PreviewRowSource> row_sources;
        std::unordered_map<std::string, bool> watched_by_name;
        std::lock_guard lock(output_mutex_);
        std::lock_guard watched_lock(watched_mutex_);
        for (const auto& symbol : preview_symbols_) {
            const auto name = QualifiedName(symbol);
            // 可标定变量已迁到「可标定目录」视图，观测视图只留观测集合。
            if (calmcar::xcp::tools::ClassifySymbolForDisplay(symbol) ==
                calmcar::xcp::tools::SymbolDisplayCategory::Calibratable)
                continue;
            ++observation_symbol_count_;
            const bool watched = std::find(watched_.begin(), watched_.end(),
                                           name) != watched_.end();
            // 目录只列父行：不展开、无读取动作行，也不读取样本。
            row_sources.push_back({name, false, false, false, 0U, false, false});
            watched_by_name.emplace(name, watched);
        }
        preview_rows_ = BuildPreviewRows(row_sources);
        // 行索引与标签同批生成：索引让观测更新只重算表格中符号占据的行。
        preview_row_index_.Rebuild(preview_rows_);
        for (const auto& row : preview_rows_) {
            preview_visible_names_.push_back(row.symbol_name);
            const auto symbol_index =
                preview_symbol_index_.find(row.symbol_name);
            const SymbolInfo* symbol =
                symbol_index == preview_symbol_index_.end()
                    ? nullptr
                    : &preview_symbols_[symbol_index->second];
            if (symbol != nullptr && !row.is_child) {
                preview_visible_index_.try_emplace(row.symbol_name,
                                                   preview_labels_.size());
            }
            const auto watched_it = watched_by_name.find(row.symbol_name);
            const bool watched =
                watched_it != watched_by_name.end() && watched_it->second;
            preview_labels_.push_back(
                symbol == nullptr
                    ? row.symbol_name + " | A2L候选已失效（Del 清理）"
                    : calmcar::xcp::tools::FormatObservationOverviewLabel(
                          *symbol, watched, current_layout_.compact));
        }

        // 空搜索结果也留一个不可操作的菜单占位行，保持列表可聚焦。
        if (preview_labels_.empty())
            preview_labels_.push_back("（当前范围没有可显示的变量）");

        const auto same_row = [&](const PreviewRow& candidate) {
            return candidate.symbol_name == old_selected_row.symbol_name &&
                   candidate.is_child == old_selected_row.is_child &&
                   candidate.is_read_action ==
                       old_selected_row.is_read_action &&
                   candidate.is_placeholder ==
                       old_selected_row.is_placeholder &&
                   candidate.element_index == old_selected_row.element_index;
        };
        auto retained =
            std::find_if(preview_rows_.begin(), preview_rows_.end(), same_row);
        if (retained == preview_rows_.end()) {
            retained = std::find_if(preview_rows_.begin(), preview_rows_.end(),
                                    [&](const PreviewRow& candidate) {
                                        return !candidate.is_child &&
                                               candidate.symbol_name ==
                                                   old_selected_row.symbol_name;
                                    });
        }
        if (retained != preview_rows_.end()) {
            preview_selected_ = static_cast<int>(
                std::distance(preview_rows_.begin(), retained));
        } else {
            preview_selected_ =
                preview_labels_.empty()
                    ? 0
                    : std::clamp(old_selected_index, 0,
                                 static_cast<int>(preview_labels_.size() - 1U));
        }
        // 状态行要显示模块归属：列表行已不再逐行重复 `module::` 前缀。
        if (preview_module_name_.empty() && !preview_symbols_.empty())
            preview_module_name_ = preview_symbols_.front().module_name;
        const std::string active_filter =
            preview_active_filter_.empty() ? "*" : preview_active_filter_;
        preview_status_ = "结果筛选 " + active_filter + "：匹配 " +
                          std::to_string(observation_symbol_count_) +
                          " 个观测变量；当前显示 " +
                          std::to_string(preview_rows_.size()) +
                          " 行 | Enter 详情，F6 观测，F7 命令";
        if (preview_filter_ != preview_active_filter_)
            preview_status_ += " | 搜索框是未提交草稿";
        // 性能日志：候选数与行数一并记录，便于定位 A2L 规模影响。
        LIBXCP_LOG_INFO(
            "UI 整表重建耗时 {:.1f} ms（候选 {} 个 / 概览 {} 行）",
            stopwatch.ElapsedMs(), preview_symbols_.size(),
            preview_rows_.size());
    }

    /**
     * @brief 重建「可标定目录」概览行与菜单文本。
     * @details 只列静态写入资格成立的 CHARACTERISTIC；行格式：
     *          `name | 已登记(若已登记) | 类型短标签`，不含实时值与单位。
     *          登记状态在 calibrate_mutex_ 下读取（锁序 output → watched →
     *          calibrate）。
     * @note B1 修复后本函数只在 UI 线程被调用（初始化/视图切换/F6/F7/搜索/
     *       calmark/calunmark 均经 UI 线程或 Post 投递），catalog_labels_ 读写
     *       不再跨线程。calibrate_mutex_ 仍保留：calibrate_names_ 由 worker
     *       线程写入，UI 读它需互斥。output_mutex_/watched_mutex_ 为历史遗留锁，
     *       其保护对象已收敛为 UI 线程独占，对本函数已无实际同步作用，按裁决
     *       暂保留、不赋予新职能，待测试稳定后择期删除。
     */
    void RebuildCatalogLabels() {
        std::lock_guard lock(output_mutex_);
        std::lock_guard watched_lock(watched_mutex_);
        std::lock_guard calibrate_lock(calibrate_mutex_);
        // catalog_labels_ 现仅由 UI 线程读写，clear 不再需要跨线程互斥；
        // 锁获取顺序仍与 RenderOutputLines 一致（output → watched → calibrate）。
        catalog_labels_.clear();
        catalog_symbols_index_.clear();
        catalog_row_by_name_.clear();
        for (std::size_t index = 0; index < preview_symbols_.size(); ++index) {
            const auto& symbol = preview_symbols_[index];
            if (calmcar::xcp::tools::ClassifySymbolForDisplay(symbol) !=
                calmcar::xcp::tools::SymbolDisplayCategory::Calibratable)
                continue;
            const auto name = QualifiedName(symbol);
            const bool registered =
                std::find(calibrate_names_.begin(), calibrate_names_.end(),
                          name) != calibrate_names_.end();
            catalog_symbols_index_.emplace(name, index);
            catalog_row_by_name_.emplace(name, catalog_labels_.size());
            catalog_labels_.push_back(
                calmcar::xcp::tools::FormatCalibrationOverviewLabel(
                    symbol, registered, current_layout_.compact));
        }
        catalog_symbol_count_ = catalog_symbols_index_.size();
        if (catalog_labels_.empty()) {
            catalog_row_by_name_.clear();
            catalog_labels_.push_back(
                "（没有可写的标定量；只读特性在观测目录视图）");
        }
        catalog_selected_ = calmcar::xcp::tools::ClampCalibrationSelection(
            catalog_selected_, catalog_labels_.size());
        const std::string active_filter =
            preview_active_filter_.empty() ? "*" : preview_active_filter_;
        catalog_status_ = "结果筛选 " + active_filter + "：匹配 " +
                          std::to_string(catalog_symbol_count_) +
                          " 个可标定变量；当前显示 " +
                          std::to_string(catalog_symbol_count_) +
                          " 行 | Enter 详情，F6 登记，F7 命令";
        if (preview_filter_ != preview_active_filter_)
            catalog_status_ += " | 搜索框是未提交草稿";
    }

    /** @brief 可标定目录里按 F3：打开只读详情。 */
    void OpenCatalogDetails() {
        // 锁内复制标签，放锁后再打开详情，避免 OpenDetailsFor 失败分支
        // 经 Say 重入 output_mutex_ 自死锁。
        std::string label;
        {
            std::lock_guard lock(output_mutex_);
            if (catalog_selected_ < 0 ||
                static_cast<std::size_t>(catalog_selected_) >=
                    catalog_labels_.size())
                return;
            label = catalog_labels_[catalog_selected_];
        }
        const auto name = calmcar::xcp::tools::CatalogRowSymbolName(label);
        if (!name.has_value()) return;
        OpenDetailsFor(*name);
    }

    /**
     * @brief 可标定目录 F6：把选中符号登记/取消登记进标定名单。
     * @details 复用 CalibrationMark/CalibrationUnmark，保持与 calmark/calunmark
     *          相同的写入资格拒绝、幂等提示与 DAQ 守卫；只登记不写 ECU，也不
     *          打开标定表单。占位行（反查不到符号名）不动作。
     */
    void ToggleCatalogRegistration() {
        // 锁内复制标签，放锁后再调 CalibrationMark/Unmark：二者内部的
        // Say/RebuildCatalogLabels 会再次获取 output_mutex_（非递归锁）。
        std::string label;
        {
            std::lock_guard lock(output_mutex_);
            if (catalog_selected_ < 0 ||
                static_cast<std::size_t>(catalog_selected_) >=
                    catalog_labels_.size())
                return;
            label = catalog_labels_[catalog_selected_];
        }
        const auto name = calmcar::xcp::tools::CatalogRowSymbolName(label);
        if (!name.has_value()) return;
        const auto found = database_.Find(*name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto canonical = QualifiedName(found.Value());
        bool registered = false;
        {
            std::lock_guard lock(calibrate_mutex_);
            registered = std::find(calibrate_names_.begin(),
                                   calibrate_names_.end(),
                                   canonical) != calibrate_names_.end();
        }
        if (registered)
            CalibrationUnmark(canonical);
        else
            CalibrationMark(canonical);
    }

    /**
     * @brief 重建「观测名单」视图的行数据与菜单文本。
     * @details 只列已加入观测集合（watched_）且分类为 Observation 的符号；
     *          共享预览行模型（BuildPreviewRows/FormatPreviewRowLabel）；展开
     *          状态（expanded_preview_names_）只影响本视图（观测目录已无展开行）。
     *          锁序与 RebuildPreviewLabels 一致：output_mutex_ → watched_mutex_。
     *          只由 UI 线程调用（F2 进入、搜索应用、刷新闭包、展开切换）。
     */
    void RebuildWatchedLabels() {
        const auto old_selected_row =
            watched_selected_ >= 0 &&
                    static_cast<std::size_t>(watched_selected_) <
                        watched_rows_.size()
                ? watched_rows_[watched_selected_]
                : PreviewRow{};
        const auto old_selected_index = watched_selected_;
        std::vector<PreviewRowSource> row_sources;
        std::unordered_map<
            std::string,
            std::optional<calmcar::xcp::tools::ObservationSnapshot>>
            samples_by_name;
        std::unordered_map<std::string, std::string> read_reasons_by_name;
        std::size_t watched_symbol_count = 0;
        {
            std::lock_guard lock(output_mutex_);
            std::lock_guard watched_lock(watched_mutex_);
            watched_labels_.clear();
            watched_rows_.clear();
            for (const auto& symbol : preview_symbols_) {
                if (calmcar::xcp::tools::ClassifySymbolForDisplay(symbol) !=
                    calmcar::xcp::tools::SymbolDisplayCategory::Observation)
                    continue;
                const auto name = QualifiedName(symbol);
                if (std::find(watched_.begin(), watched_.end(), name) ==
                    watched_.end())
                    continue;
                ++watched_symbol_count;
                const auto sample = observation_model_.Find(name);
                const bool expanded = expanded_preview_names_.contains(name);
                const bool has_sample =
                    sample.has_value() && sample->has_value;
                const auto read_reason = PreviewReadUnsupportedReason(symbol);
                // 名单行全部是已采样符号：单次读取只在 POLL/DAQ 都停止时允许。
                const bool manual_read_available =
                    !watching_.load() && !DaqRunning() && read_reason.empty();
                row_sources.push_back(
                    {name, expanded, has_sample,
                     has_sample && sample->is_array,
                     has_sample && sample->is_array
                         ? sample->array_values.size()
                         : 0U,
                     !symbol.dimensions.empty(), manual_read_available});
                samples_by_name.emplace(name, sample);
                read_reasons_by_name.emplace(name, read_reason);
            }
            watched_rows_ = BuildPreviewRows(row_sources);
            // 行索引与标签同批生成：观测更新只重算该符号占据的行。
            watched_row_index_.Rebuild(watched_rows_);
            for (const auto& row : watched_rows_) {
                const auto symbol_index =
                    preview_symbol_index_.find(row.symbol_name);
                const SymbolInfo* symbol =
                    symbol_index == preview_symbol_index_.end()
                        ? nullptr
                        : &preview_symbols_[symbol_index->second];
                const auto sample_it = samples_by_name.find(row.symbol_name);
                const auto reason_it =
                    read_reasons_by_name.find(row.symbol_name);
                const std::optional<calmcar::xcp::tools::ObservationSnapshot>
                    sample = sample_it == samples_by_name.end()
                                 ? std::nullopt
                                 : sample_it->second;
                const std::string read_reason =
                    reason_it == read_reasons_by_name.end()
                        ? std::string()
                        : reason_it->second;
                watched_labels_.push_back(FormatPreviewRowLabel(
                    row, symbol, sample, true, read_reason));
            }
            // 空名单也留一个不可操作的占位行，保持列表可聚焦。
            if (watched_labels_.empty())
                watched_labels_.push_back(
                    "（尚未选择观测变量；在观测目录按 F6 加入）");
            // 选中行按行身份保留，与预览重建策略一致。
            const auto same_row = [&](const PreviewRow& candidate) {
                return candidate.symbol_name == old_selected_row.symbol_name &&
                       candidate.is_child == old_selected_row.is_child &&
                       candidate.is_read_action ==
                           old_selected_row.is_read_action &&
                       candidate.is_placeholder ==
                           old_selected_row.is_placeholder &&
                       candidate.element_index ==
                           old_selected_row.element_index;
            };
            auto retained = std::find_if(watched_rows_.begin(),
                                         watched_rows_.end(), same_row);
            if (retained == watched_rows_.end()) {
                retained = std::find_if(
                    watched_rows_.begin(), watched_rows_.end(),
                    [&](const PreviewRow& candidate) {
                        return !candidate.is_child &&
                               candidate.symbol_name ==
                                   old_selected_row.symbol_name;
                    });
            }
            if (retained != watched_rows_.end()) {
                watched_selected_ = static_cast<int>(
                    std::distance(watched_rows_.begin(), retained));
            } else {
                watched_selected_ =
                    watched_labels_.empty()
                        ? 0
                        : std::clamp(
                              old_selected_index, 0,
                              static_cast<int>(watched_labels_.size() - 1U));
            }
            const auto run_state = daq_running_.load() ? "DAQ 采样中"
                                   : watching_.load()  ? "POLL 采样中"
                                                       : "已停止";
            watched_status_ =
                "观测名单 " + std::to_string(watched_symbol_count) + " 项 · " +
                run_state + " | Enter 展开/读取，F3 详情，F6/Del 移出";
        }
        // 预置/搜索应用可能发生在界面创建之前；只准备数据，不发重绘事件。
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 观测名单 Enter：展开/折叠父行，或对读取动作行发起单次读取。 */
    void ActivateWatchedRow() {
        // 锁内复制行映射，放锁后再分派：展开/读取路径会重新获取 output_mutex_。
        PreviewRow row;
        {
            std::lock_guard lock(output_mutex_);
            if (watched_selected_ < 0 ||
                static_cast<std::size_t>(watched_selected_) >=
                    watched_rows_.size())
                return;
            row = watched_rows_[watched_selected_];
        }
        if (row.symbol_name.empty()) return;
        switch (calmcar::xcp::tools::ActionForPreviewRow(row)) {
            case calmcar::xcp::tools::PreviewRowAction::ToggleExpansion:
                ToggleWatchedExpansion(row.symbol_name);
                break;
            case calmcar::xcp::tools::PreviewRowAction::ReadOnce:
                SubmitPreviewReadOnce(row.symbol_name);
                break;
            case calmcar::xcp::tools::PreviewRowAction::Ignore:
                break;
        }
    }

    /**
     * @brief 观测名单的展开切换：记录在 expanded_preview_names_ 中。
     * @param name 要展开/折叠的符号规范名。
     * @details 观测目录已无展开行，展开状态只影响观测名单，重建名单即可；
     *          顺带清掉该符号在观测目录中可能残留的旧展开状态。
     */
    void ToggleWatchedExpansion(const std::string& name) {
        const auto [expanded, inserted] = expanded_preview_names_.insert(name);
        if (!inserted) expanded_preview_names_.erase(expanded);
        RebuildWatchedLabels();
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 观测名单 F6/Del：把选中行符号移出观测集合。 */
    void RemoveWatchedRow() {
        // 锁内复制符号名，放锁后再调 Remove：Remove 经 Say/刷新路径重入锁。
        std::string name;
        {
            std::lock_guard lock(output_mutex_);
            if (watched_selected_ < 0 ||
                static_cast<std::size_t>(watched_selected_) >=
                    watched_rows_.size())
                return;
            name = watched_rows_[watched_selected_].symbol_name;
        }
        if (name.empty()) return;
        // DAQ 运行期拒绝与提示由 Remove 内部处理；移出后经刷新闭包重建两视图。
        Remove(name);
    }

    /** @brief 观测名单 F3：打开只读详情。 */
    void OpenWatchedDetails() {
        // 同 RemoveWatchedRow：锁内复制、放锁后打开详情，避免 Say 重入锁自死锁。
        std::string name;
        {
            std::lock_guard lock(output_mutex_);
            if (watched_selected_ < 0 ||
                static_cast<std::size_t>(watched_selected_) >=
                    watched_rows_.size())
                return;
            name = watched_rows_[watched_selected_].symbol_name;
        }
        if (name.empty()) return;
        OpenDetailsFor(name);
    }

    /** @brief 保存一次成功样本；保留最近值并刷新预览行。 */
    void RecordObservationValue(const std::string& name,
                                const std::string& value,
                                const std::string& status,
                                const std::string& timestamp) {
        {
            std::lock_guard lock(output_mutex_);
            observation_model_.UpdateValue(name, value, status, timestamp);
        }
        RequestPreviewRefresh(name);
        // 观测名单行走增量刷新（UpdatePreviewLabel），无需逐样本整表重建。
        if (view_selected_ == 3) RebuildCalibrationView();
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 保存失败状态但保留最近成功值，并标为旧样本。 */
    void RecordObservationFailure(const std::string& name,
                                  const std::string& status,
                                  const std::string& timestamp) {
        {
            std::lock_guard lock(output_mutex_);
            observation_model_.MarkFailure(name, status, timestamp);
        }
        RequestPreviewRefresh(name);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 新增采样项后保留旧值并显示等待状态。 */
    void RecordObservationPending(const std::string& name) {
        {
            std::lock_guard lock(output_mutex_);
            observation_model_.MarkPending(name);
        }
        RequestPreviewRefresh(name);
    }

    /**
     * @brief 只刷新观测名单中某个符号占据的行，避免高速采样时重建整张表。
     * @param name 符号规范名。
     * @note 展开符号的父行与全部子值行一起刷新，代价为 O(该符号行数)；
     *       符号不在当前观测名单行集合时什么也不做。两个目录概览页不含
     *       实时值，因此这里不再触碰它们的文本。
     */
    void UpdatePreviewLabel(const std::string& name) {
        std::lock_guard lock(output_mutex_);
        std::lock_guard watched_lock(watched_mutex_);
        const auto symbol_index = preview_symbol_index_.find(name);
        if (symbol_index == preview_symbol_index_.end()) return;
        const auto& symbol = preview_symbols_[symbol_index->second];
        const bool watched =
            std::find(watched_.begin(), watched_.end(), name) != watched_.end();
        const auto sample = observation_model_.Find(name);
        const auto read_reason = PreviewReadUnsupportedReason(symbol);
        // 观测名单行含实时值：行索引覆盖该符号的父行与全部子行。
        static_cast<void>(calmcar::xcp::tools::RefreshPreviewRows(
            watched_labels_, watched_row_index_, name,
            [&](std::size_t row_index) {
                return FormatPreviewRowLabel(watched_rows_[row_index], &symbol,
                                             sample, watched, read_reason);
            }));
    }

    /** @brief 将展开行的一次性读取提交到后台命令线程。 */
    void SubmitPreviewReadOnce(const std::string& name) {
        if (DaqRunning()) {
            RecordObservationFailure(name, "DAQ运行期间不能执行单次读取。",
                                     LocalTimestamp());
            return;
        }
        const auto symbol_index = preview_symbol_index_.find(name);
        if (symbol_index == preview_symbol_index_.end()) {
            RecordObservationFailure(name, "A2L变量已不在当前预览结果中。",
                                     LocalTimestamp());
            return;
        }
        const auto reason = PreviewReadUnsupportedReason(
            preview_symbols_[symbol_index->second]);
        if (!reason.empty()) {
            RecordObservationFailure(name, "单次读取拒绝：" + reason,
                                     LocalTimestamp());
            return;
        }
        if (!SubmitCommand("previewread", std::nullopt, {}, std::nullopt,
                           std::nullopt, std::optional<std::string>{name}))
            RecordObservationFailure(name, "单次读取未能进入命令队列。",
                                     LocalTimestamp());
    }

    /**
     * @brief 按规范名打开标定表单（预览与标定视图共用）。
     * @param name `module::name` 形式的规范名。
     * @details 与预览进入标定表单的行为完全一致：填好当前值草稿、打开发布
     *          弹窗，并把该符号登记进标定名单（只登记，不写 ECU）。
     */
    void OpenCalibrationFor(const std::string& name) {
        const auto symbol = database_.Find(name);
        if (!symbol.HasValue()) {
            Say("A2L 中已找不到 " + name + "，无法打开标定表单。");
            return;
        }
        modal_symbol_info_ = symbol.Value();
        modal_element_index_text_ =
            RequiresElementIndex(*modal_symbol_info_) ? "0" : "";
        {
            std::lock_guard lock(output_mutex_);
            static_cast<void>(calibration_form_.Select(name, true));
            const auto sample = observation_model_.Find(name);
            if (sample.has_value() && sample->has_value && !sample->is_array)
                static_cast<void>(
                    calibration_form_.Apply(calibration_form_.Snapshot(),
                                            sample->status, sample->value));
        }
        if (!variable_modal_.OpenCalibration(name, current_layout_)) {
            modal_symbol_info_.reset();
            Say("无法打开标定表单，请检查终端尺寸和 A2L 符号。");
            return;
        }
        modal_page_selected_ = 1;
        calibration_modal_active_ = true;
        modal_visible_ = true;
        // F4 打开标定表单即把该符号登记进标定名单：登记只影响 `save`
        // 写出的清单，不写 ECU；真正写入仍要走表单里的"申请写入"。
        MarkCalibrationOnOpen(modal_symbol_info_);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /**
     * @brief 把当前打开的标定对象登记进标定名单（只登记，不写 ECU）。
     * @param symbol 正在编辑的符号；空值表示没有可登记对象。
     * @details 准入条件与 `calmark` 命令保持一致：必须能作为标定对象
     *          （`SymbolWriteUnsupportedReason()` 为空）。已登记时不重复
     *          记录也不刷屏，避免每次按 F4 都往结果区写一行。
     */
    void MarkCalibrationOnOpen(const std::optional<SymbolInfo>& symbol) {
        if (!symbol.has_value()) return;
        // 准入与可标定目录同一静态判据（含固定轴 CURVE）。
        if (calmcar::xcp::tools::ClassifySymbolForDisplay(*symbol) !=
            calmcar::xcp::tools::SymbolDisplayCategory::Calibratable)
            return;
        const auto canonical = QualifiedName(*symbol);
        {
            std::lock_guard lock(calibrate_mutex_);
            if (std::find(calibrate_names_.begin(), calibrate_names_.end(),
                          canonical) != calibrate_names_.end())
                return;
            calibrate_names_.push_back(canonical);
        }
        Say("已登记标定对象: " + canonical);
        RebuildCalibrationView();
        RebuildCatalogLabels();
    }

    /**
     * @brief 按规范名打开只读详情（标定视图 F3 使用）。
     * @param name `module::name` 形式的规范名。
     */
    void OpenDetailsFor(const std::string& name) {
        if (terminal_too_small_.load()) {
            Say("窗口小于 80×24，变量详情和编辑操作已禁用。");
            return;
        }
        if (name.empty()) return;
        const auto symbol = database_.Find(name);
        if (!symbol.HasValue()) {
            Say("A2L 中已找不到 " + name + "，无法打开详情。");
            return;
        }
        modal_symbol_info_ = symbol.Value();
        modal_element_index_text_.clear();
        calibration_modal_active_ = false;
        const auto layout = current_layout_;
        if (!variable_modal_.Open(name, layout)) {
            modal_symbol_info_.reset();
            Say("无法打开变量详情，请检查终端尺寸和A2L符号。");
            return;
        }
        modal_page_selected_ = 0;
        modal_visible_ = true;
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief F3 打开只读详情；列表位置与搜索词不变。 */
    void OpenPreviewDetails() {
        if (terminal_too_small_.load()) {
            Say("窗口小于 80×24，变量详情和编辑操作已禁用。");
            return;
        }
        if (preview_selected_ < 0 ||
            static_cast<std::size_t>(preview_selected_) >= preview_rows_.size())
            return;
        const auto name = preview_rows_[preview_selected_].symbol_name;
        if (name.empty()) return;
        const auto symbol = preview_symbol_index_.find(name);
        if (symbol == preview_symbol_index_.end()) return;
        modal_symbol_info_ = preview_symbols_[symbol->second];
        modal_element_index_text_.clear();
        calibration_modal_active_ = false;
        const auto layout = current_layout_;
        if (!variable_modal_.Open(name, layout)) {
            modal_symbol_info_.reset();
            Say("无法打开变量详情，请检查终端尺寸和A2L符号。");
            return;
        }
        modal_page_selected_ = 0;
        modal_visible_ = true;
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /**
     * @brief 关闭详情并丢弃草稿；底层列表筛选/选择/滚动保持原样。
     * @param revoke_confirmation 是否撤销尚未派发的确认票据。
     */
    void CloseVariableModal(bool revoke_confirmation = true) {
        if (variable_modal_.Page() ==
            calmcar::xcp::tools::VariableModalPage::Confirmation) {
            if (revoke_confirmation) ResolveConfirmation(false);
        }
        if (revoke_confirmation) confirmation_gate_.Cancel();
        const bool closing_calibration = calibration_modal_active_;
        variable_modal_.Close();
        modal_visible_ = false;
        modal_page_selected_ = 0;
        modal_symbol_info_.reset();
        modal_element_index_text_.clear();
        calibration_modal_active_ = false;
        if (closing_calibration) {
            std::lock_guard lock(output_mutex_);
            static_cast<void>(calibration_form_.Select({}, true));
        }
        ApplyPendingPreviewSearchResult();
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 在预览列表中切换当前符号的观测集合成员资格。 */
    void TogglePreviewWatch() {
        if (preview_selected_ < 0 ||
            static_cast<std::size_t>(preview_selected_) >= preview_rows_.size())
            return;
        const auto& name = preview_rows_[preview_selected_].symbol_name;
        if (name.empty()) return;
        if (IsWatched(name))
            Remove(name);
        else
            Add(name);
    }

    /** @brief 由后台更新触发；样本/观测集合变化统一回到界面线程。 */
    void RequestPreviewRefresh(std::string name = {}, bool rebuild = false) {
        {
            std::lock_guard lock(preview_refresh_mutex_);
            if (rebuild)
                preview_refresh_all_ = true;
            else if (!name.empty())
                preview_refresh_pending_.insert(std::move(name));
        }
        SchedulePreviewRefresh();
    }

    /** @brief 将待处理样本更新合并成一个 FTXUI UI 线程事件。 */
    void SchedulePreviewRefresh() {
        if (!screen_) return;
        bool expected = false;
        if (!preview_refresh_posted_.compare_exchange_strong(expected, true))
            return;
        screen_->Post(ftxui::Closure([this] {
            std::vector<std::string> names;
            bool rebuild = false;
            {
                std::lock_guard lock(preview_refresh_mutex_);
                rebuild = std::exchange(preview_refresh_all_, false);
                names.assign(preview_refresh_pending_.begin(),
                             preview_refresh_pending_.end());
                preview_refresh_pending_.clear();
                preview_refresh_posted_.store(false);
            }
            if (rebuild) {
                RebuildPreviewLabels();
                // 观测集合成员变化（watch/unwatch/F6/Del）经此路径同步名单视图。
                RebuildWatchedLabels();
            } else
                for (const auto& name : names) UpdatePreviewLabel(name);
            bool pending = false;
            {
                std::lock_guard lock(preview_refresh_mutex_);
                pending =
                    preview_refresh_all_ || !preview_refresh_pending_.empty();
            }
            if (pending) SchedulePreviewRefresh();
        }));
    }

    /** @brief 一次命令及表单不可变快照，避免后台再读取新选择。 */
    struct CommandRequest {
        std::string text; /**< 命令文本。 */
        std::optional<calmcar::xcp::tools::CalibrationSelection::Snapshot>
            calibration;    /**< 表单所选变量与选择代际。 */
        std::string target; /**< 表单提交时的目标物理值。 */
        std::optional<std::uint64_t>
            preview_revision; /**< 搜索输入提交代际。 */
        std::optional<std::uint64_t>
            element_index; /**< 标定表单提交的0基元素索引。 */
        std::optional<std::string>
            preview_read_symbol; /**< 展开预览行发起的一次性读取符号。 */
    };

    /** @brief 在详情弹窗打开期间延迟列表重建，保护背景列表上下文。 */
    struct PendingPreviewSearchResult {
        std::uint64_t generation{0};                   /**< A2L查询代际。 */
        std::string pattern;                           /**< 实际查询文本。 */
        std::optional<std::uint64_t> preview_revision; /**< 输入草稿代际。 */
        std::vector<SymbolInfo> symbols;               /**< 搜索结果快照。 */
    };

    /** @brief 将命令提交到后台队列，避免 XCP 操作阻塞界面线程。 */
    bool SubmitCommand(
        const std::string& command,
        std::optional<calmcar::xcp::tools::CalibrationSelection::Snapshot>
            calibration = std::nullopt,
        std::string target = {},
        std::optional<std::uint64_t> preview_revision = std::nullopt,
        std::optional<std::uint64_t> element_index = std::nullopt,
        std::optional<std::string> preview_read_symbol = std::nullopt) {
        if (command.empty()) return true;
        const bool control =
            command == "stop" || command == "quit" || command == "exit";
        bool rejected = false;
        {
            std::lock_guard lock(command_queue_mutex_);
            if (!control && (worker_busy_.load() || !command_queue_.empty())) {
                rejected = true;
            } else if (control) {
                control_cancel_.store(true);
                confirmation_gate_.Cancel();
                command_queue_.push_front({command, std::move(calibration),
                                           std::move(target), preview_revision,
                                           element_index,
                                           std::move(preview_read_symbol)});
            } else {
                command_queue_.push_back({command, std::move(calibration),
                                          std::move(target), preview_revision,
                                          element_index,
                                          std::move(preview_read_symbol)});
            }
        }
        if (rejected) {
            Say("操作正在执行；普通命令不排队，请稍后重试。");
            return false;
        }
        if (command == "stop" || command == "quit" || command == "exit") {
            watching_.store(false);
            wait_cv_.notify_all();
        }
        command_cv_.notify_one();
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
        return true;
    }

    /**
     * @brief 内部控制命令入队桥（健康监控线程 → worker）：不经 UI 线程、不弹提示。
     * @param command 内部命令文本（`__probe__` / `__link_lost__`）。
     * @param control 是否 control 类（不可被忙拒绝、push_front、置取消标志）。
     * @return 受理返回 true；worker 停止/普通命令忙时返回 false。
     * @details 由 ConnectionController 的 submit_command 回调在健康线程调用。
     */
    bool SubmitInternalCommand(const std::string& command, bool control) {
        if (worker_stop_.load()) return false;
        {
            std::lock_guard lock(command_queue_mutex_);
            CommandRequest request;
            request.text = command;
            if (control) {
                control_cancel_.store(true);
                confirmation_gate_.Cancel();
                command_queue_.push_front(std::move(request));
            } else {
                // 探活是低优先级内部命令：忙时不排队、不计失败（§6.4）。
                if (worker_busy_.load() || !command_queue_.empty()) return false;
                command_queue_.push_back(std::move(request));
            }
        }
        command_cv_.notify_one();
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
        return true;
    }

    /** @brief 后台串行执行命令和需要确认的操作。 */
    void CommandLoop() {
        while (true) {
            CommandRequest request;
            {
                std::unique_lock lock(command_queue_mutex_);
                command_cv_.wait(lock, [this] {
                    return worker_stop_.load() || !command_queue_.empty();
                });
                if (command_queue_.empty() && worker_stop_.load()) return;
                request = std::move(command_queue_.front());
                command_queue_.pop_front();
                if (request.text != "stop" && request.text != "quit" &&
                    request.text != "exit")
                    control_cancel_.store(false);
                worker_busy_.store(true);
            }
            bool keep_running = true;
            try {
                keep_running = Execute(request);
            } catch (const std::exception& e) {
                Say("命令执行异常: " + std::string(e.what()));
            } catch (...) {
                Say("命令执行发生未知异常。");
            }
            // 用户命令成功即活性证据：清零健康探活的连续失败计数（§6.4）。
            if (keep_running && controller_->IsConnected() &&
                request.text.rfind("__", 0) != 0) {
                controller_->RecordProbeSuccess();
            }
            worker_busy_.store(false);
            if (!keep_running) {
                if (screen_) screen_->Exit();
                return;
            }
        }
    }

    /**
     * @brief 在模态窗口中请求确认并等待用户选择；无明确接受则取消。
     * @param prompt 危险操作完整说明。
     * @param calibration_context 确认完成后是否返回独立标定页。
     * @return 本次有效确认票据；拒绝/退出/尺寸不足时为空。
     */
    std::optional<calmcar::xcp::tools::ConfirmationGate::Ticket> Confirm(
        const std::string& prompt, bool calibration_context = false) {
        if (worker_stop_.load() || control_cancel_.load()) return std::nullopt;
        if (terminal_too_small_.load()) {
            Say("终端尺寸不足（至少 80×24）；危险操作未发送。");
            return std::nullopt;
        }
        Say(prompt);
        const auto ticket = confirmation_gate_.Begin();
        if (worker_stop_.load() || control_cancel_.load())
            confirmation_gate_.Cancel();
        if (!screen_) {
            confirmation_gate_.Cancel();
            return std::nullopt;
        }
        screen_->Post(ftxui::Closure([this, ticket, prompt,
                                      calibration_context] {
            if (!confirmation_gate_.Pending() ||
                confirmation_gate_.CurrentTicket() != ticket)
                return;
            const auto terminal = ftxui::Terminal::Size();
            current_layout_ = calmcar::xcp::tools::CalculateTuiLayout(
                terminal.dimx, terminal.dimy);
            terminal_too_small_.store(current_layout_.too_small);
            if (current_layout_.too_small) {
                confirmation_gate_.Resolve(ticket, false);
                Say("终端尺寸不足；危险操作默认取消，未发送。");
                return;
            }
            const bool opened =
                calibration_context
                    ? variable_modal_.BeginConfirmation(true, current_layout_)
                    : variable_modal_.OpenCommandConfirmation(current_layout_);
            if (!opened) {
                confirmation_gate_.Resolve(ticket, false);
                return;
            }
            confirmation_prompt_ = prompt;
            modal_page_selected_ = 2;
            modal_visible_ = true;
        }));
        const bool accepted = confirmation_gate_.Wait(ticket, worker_stop_);
        if (screen_) {
            screen_->Post(ftxui::Closure([this, calibration_context] {
                if (calibration_context) {
                    variable_modal_.CompleteConfirmation();
                    modal_visible_ = variable_modal_.IsOpen();
                    modal_page_selected_ =
                        variable_modal_.Page() ==
                                calmcar::xcp::tools::VariableModalPage::
                                    Calibration
                            ? 1
                            : 0;
                } else {
                    CloseVariableModal(false);
                }
            }));
        }
        if (!accepted) return std::nullopt;
        return ticket;
    }

    /** @brief 将当前模态页的明确选择交回命令线程。 */
    void ResolveConfirmation(bool accepted) {
        confirmation_gate_.Resolve(confirmation_gate_.CurrentTicket(),
                                   accepted);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 判断后台命令所属的选择是否仍是当前表单选择。 */
    bool CalibrationSelectionMatches(
        const calmcar::xcp::tools::CalibrationSelection::Snapshot& selection) {
        std::lock_guard lock(output_mutex_);
        return calibration_form_.Matches(selection);
    }

    /** @brief 只允许所选变量与代际一致的业务结果更新标定表单。 */
    void UpdateCalibrationState(
        const calmcar::xcp::tools::CalibrationSelection::Snapshot& selection,
        const std::string& status,
        std::optional<std::string> current = std::nullopt) {
        std::lock_guard lock(output_mutex_);
        static_cast<void>(
            calibration_form_.Apply(selection, status, std::move(current)));
    }

    /**
     * @brief 直接改写标定表单的状态行（界面线程的本地拒绝反馈）。
     * @details 用于「还没进入异步命令」就被拒绝的分支：这些分支没有业务结果，
     *          无法走 UpdateCalibrationState，而 Say 写的是被模态窗口遮挡的
     *          主面板，因此必须显式更新表单状态并触发重绘。
     * @param status 要展示给用户的状态文本。
     */
    void SetCalibrationFormStatus(const std::string& status) {
        {
            std::lock_guard lock(output_mutex_);
            calibration_form_.status = status;
        }
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 判断详情对象是否需要0基元素索引输入。 */
    bool RequiresElementIndex(const SymbolInfo& symbol) const {
        return !symbol.dimensions.empty() ||
               (symbol.kind == SymbolKind::Characteristic &&
                symbol.characteristic_type == CharacteristicType::Curve);
    }

    /** @brief 当前详情是否满足安全的手动读取能力。 */
    std::string ModalReadUnsupportedReason() const {
        if (!modal_symbol_info_.has_value()) return "未选择变量";
        const auto& symbol = *modal_symbol_info_;
        const auto reason =
            calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(symbol);
        if (!reason.empty()) return reason;
        if (RequiresElementIndex(symbol)) {
            const auto index = calmcar::xcp::tools::ParseElementIndex(
                modal_element_index_text_);
            if (!index) return "请输入有效的0基元素索引";
            if (symbol.dimensions.empty() ||
                *index >= symbol.dimensions.front().extent)
                return "元素索引超出范围";
        }
        return {};
    }

    /** @brief 当前详情是否满足标量VALUE/固定轴CURVE点写入策略。 */
    std::string ModalWriteUnsupportedReason() const {
        if (!modal_symbol_info_.has_value()) return "未选择变量";
        const auto& symbol = *modal_symbol_info_;
        std::string reason;
        if (symbol.kind == SymbolKind::Characteristic &&
            symbol.characteristic_type == CharacteristicType::Curve) {
            const auto index = calmcar::xcp::tools::ParseElementIndex(
                modal_element_index_text_);
            if (!index) return "请输入有效的0基曲线点索引";
            reason = calmcar::xcp::tools::CurvePointWriteUnsupportedReason(
                symbol, *index);
        } else {
            reason = calmcar::xcp::tools::SymbolWriteUnsupportedReason(symbol);
        }
        if (!reason.empty()) return reason;
        // P2：A2L 未声明段页事实时不再拒绝（段页是可选能力），写入资格交由运行时
        // 页校验决定；判定依据通过 ModalCalibrationPageNote() 单独展示。
        if (!calmcar::xcp::tools::HasCalibrationPageFacts(symbol)) return {};
        for (const auto& page : symbol.memory_segment->pages) {
            if (calmcar::xcp::tools::CalibrationPageWriteUnsupportedReason(
                    symbol, page.number, calmcar::xcp::PageAccessType::DontCare)
                    .empty())
                return {};
        }
        return "A2L未声明允许无条件XCP写入的PAGE";
    }

    /**
     * @brief 写入资格的页判定依据（无附注时返回空串）。
     * @details 用于界面区分"确实不可写"与"A2L 缺段页声明、按单页放行"。
     */
    std::string ModalCalibrationPageNote() const {
        if (!modal_symbol_info_.has_value()) return {};
        return calmcar::xcp::tools::CalibrationPageNote(*modal_symbol_info_,
                                                       calibration_page_facts_);
    }

    /** @brief 标定页读取依赖独立的标定选择快照。 */
    void SubmitCalibrationRead() {
        calmcar::xcp::tools::CalibrationSelection::Snapshot selection;
        {
            std::lock_guard lock(output_mutex_);
            selection = calibration_form_.Snapshot();
        }
        if (selection.name.empty() || !modal_symbol_info_.has_value()) return;
        std::optional<std::uint64_t> element_index;
        if (RequiresElementIndex(*modal_symbol_info_)) {
            element_index = calmcar::xcp::tools::ParseElementIndex(
                modal_element_index_text_);
            if (!element_index) {
                Say("请输入有效的0基元素索引。");
                return;
            }
        }
        SubmitCommand("calread", std::move(selection), {}, std::nullopt,
                      element_index);
    }

    /** @brief 将详情弹窗中的目标值交给既有预读/确认/回写路径。 */
    void SubmitCalibrationWrite() {
        if (!modal_symbol_info_.has_value()) {
            SetCalibrationFormStatus("尚未选择变量；请先在列表中选中对象");
            return;
        }
        const std::string reason = ModalWriteUnsupportedReason();
        if (!reason.empty()) {
            SetCalibrationFormStatus("拒绝写入：" + reason);
            Say("该变量不允许写入: " + reason);
            return;
        }
        std::optional<std::uint64_t> element_index;
        if (modal_symbol_info_->kind == SymbolKind::Characteristic &&
            modal_symbol_info_->characteristic_type ==
                CharacteristicType::Curve)
            element_index = calmcar::xcp::tools::ParseElementIndex(
                modal_element_index_text_);
        calmcar::xcp::tools::CalibrationSelection::Snapshot selection;
        std::string target;
        {
            std::lock_guard lock(output_mutex_);
            selection = calibration_form_.Snapshot();
            target = calibration_form_.target;
        }
        if (selection.name.empty() || target.empty() ||
            selection.name != QualifiedName(*modal_symbol_info_)) {
            SetCalibrationFormStatus("请选择有效标量VALUE或曲线点，并填写目标物理值");
            Say("请选择有效标量VALUE或曲线点，并填写目标物理值。");
            return;
        }
        SubmitCommand("calwrite", std::move(selection), std::move(target),
                      std::nullopt, element_index);
    }

    /** @brief 在UI线程应用搜索结果；模态期间先暂存以锁定背景列表。 */
    void ApplyPreviewSearchResult(PendingPreviewSearchResult result) {
        if (result.generation != preview_search_generation_.load()) return;
        if (result.preview_revision.has_value() &&
            !preview_input_revision_.Matches(*result.preview_revision)) {
            preview_status_ =
                "搜索输入已修改；保留当前列表，按 Enter 执行新搜索。";
            if (screen_) screen_->PostEvent(ftxui::Event::Custom);
            return;
        }
        if (variable_modal_.BlocksBackgroundListUpdates()) {
            pending_preview_search_result_ = std::move(result);
            return;
        }

        modal_symbol_info_.reset();
        variable_modal_.Close();
        modal_page_selected_ = 0;
        preview_symbols_ = std::move(result.symbols);
        preview_symbol_index_.clear();
        for (std::size_t index = 0; index < preview_symbols_.size(); ++index)
            preview_symbol_index_[QualifiedName(preview_symbols_[index])] =
                index;
        preview_active_filter_ = result.pattern == "*" ? "" : result.pattern;
        if (result.preview_revision.has_value() &&
            preview_input_revision_.Matches(*result.preview_revision))
            preview_filter_ = preview_active_filter_;
        // 性能观测：应用结果含建索引与整表重建，是搜索后那一跳的主要成本。
        const PerfStopwatch stopwatch;
        RebuildPreviewLabels();
        RebuildCatalogLabels();
        RebuildWatchedLabels();
        LIBXCP_LOG_INFO("UI 应用搜索结果耗时 {:.1f} ms（{} 个候选，筛选 {}）",
                        stopwatch.ElapsedMs(), preview_symbols_.size(),
                        preview_active_filter_.empty() ? "*"
                                                       : preview_active_filter_);
    }

    /** @brief 模态关闭后应用仍有效的延迟搜索结果。 */
    void ApplyPendingPreviewSearchResult() {
        if (!pending_preview_search_result_.has_value()) return;
        auto result = std::move(*pending_preview_search_result_);
        pending_preview_search_result_.reset();
        ApplyPreviewSearchResult(std::move(result));
    }

    /** @brief 搜索可展示详情的 MEASUREMENT/CHARACTERISTIC 符号。 */
    void FindPreviewCandidates(
        const std::string& pattern,
        std::optional<std::uint64_t> preview_revision = std::nullopt) {
        const auto generation = ++preview_search_generation_;
        // 性能观测：A2L 检索是库内全量线性扫描，耗时随符号总数线性增长。
        const PerfStopwatch search_stopwatch;
        auto count = database_.Count();
        if (!count.HasValue()) {
            Say("A2L Count 失败: " + count.ErrorInfo().message);
            return;
        }
        std::string query = pattern.empty() ? "*" : pattern;
        if (query.find_first_of("*?") == std::string::npos)
            query = "*" + query + "*";
        auto result =
            database_.Search(query, std::max<std::size_t>(1, count.Value()));
        if (!result.HasValue()) {
            Say("A2L Search 失败: " + result.ErrorInfo().message);
            return;
        }
        // 性能日志：检索耗时与命中/过滤后的数量分开记，命中数是渲染成本的真正输入。
        LIBXCP_LOG_INFO("UI 候选检索耗时 {:.1f} ms（模式 {} / 命中 {} 个 / 库内共 {} 个）",
                        search_stopwatch.ElapsedMs(), query,
                        result.Value().size(), count.Value());
        std::vector<SymbolInfo> symbols;
        for (const auto& symbol : result.Value()) {
            if ((!options_.module.empty() &&
                 symbol.module_name != options_.module) ||
                (symbol.kind != SymbolKind::Measurement &&
                 symbol.kind != SymbolKind::Characteristic))
                continue;
            symbols.push_back(symbol);
        }
        const auto candidate_count = symbols.size();
        auto apply = [this, generation, pattern, preview_revision,
                      symbols = std::move(symbols)]() mutable {
            ApplyPreviewSearchResult(PendingPreviewSearchResult{
                generation, pattern, preview_revision, std::move(symbols)});
        };
        if (screen_)
            screen_->Post(ftxui::Closure(std::move(apply)));
        else
            apply();
        Say("找到 " + std::to_string(candidate_count) +
            " 个 MEASUREMENT/CHARACTERISTIC 详情候选；详情页标明可读写范围。");
    }

    /**
     * @brief 从当前生效连接构造端点指纹（B2）。
     * @return 有生效连接时返回其 host/port/transport 指纹；否则 std::nullopt。
     * @details 仅 worker 线程调用（连接/断开流水线内）。纯值拷贝，不持引用。
     */
    [[nodiscard]] std::optional<calmcar::xcp::tools::EndpointFingerprint>
    CurrentEndpointFingerprint() const {
        const auto& effective = controller_->Effective();
        if (!effective.has_value()) return std::nullopt;
        calmcar::xcp::tools::EndpointFingerprint fingerprint;
        fingerprint.host = effective->host;
        fingerprint.port = effective->port;
        fingerprint.transport = effective->transport;
        return fingerprint;
    }

    /**
     * @brief 当前生效端点的可读描述（host:port (transport)），供提示文案使用。
     * @return 有生效连接时返回描述串；否则「未知」。
     * @details 仅 worker 线程调用；host/port 由 A2L 提供时可能为空/0，照实显示。
     */
    [[nodiscard]] std::string CurrentEndpointDescription() const {
        const auto& effective = controller_->Effective();
        if (!effective.has_value()) return "未知";
        return effective->host + ":" + std::to_string(effective->port) +
               " (" + effective->transport + ")";
    }

    /**
     * @brief 连接成功后消费「自动恢复采样」意图（B2 修复）。
     * @details 仅 worker 线程调用。清除 resume_pending_ 后，用断开时记录的端点
     *          指纹与当前生效端点比对：一致才自动恢复采样（重发 FREE_DAQ）；
     *          端点已变化或指纹缺失则取消自动恢复并提示用户手动 watch 重新确认，
     *          避免把上一个 ECU 的 FREE_DAQ 授权误用到新 ECU。无论是否恢复都
     *          清空记录的指纹。
     */
    void ConsumeAutoResume() {
        if (!resume_pending_) return;
        resume_pending_ = false;
        const auto recorded = resume_endpoint_;
        resume_endpoint_.reset();
        if (calmcar::xcp::tools::ShouldAutoResumeOnEndpoint(
                recorded, CurrentEndpointFingerprint())) {
            StartWatch(true);
            return;
        }
        Say("自动恢复已取消：当前端点（" + CurrentEndpointDescription() +
            "）与断开前的采样端点不一致或无法确认。如需继续采样请输入 watch 重新确认。");
    }

    /**
     * @brief `connect` 命令：建立连接并在需要时自动恢复采样（§6.2）。
     * @details 只在 worker 线程调用；连接失败不退出界面。
     */
    void ConnectCommand() {
        if (!controller_->Connect()) return;
        profile_configured_ = false;
        ConsumeAutoResume();
    }

    /**
     * @brief `disconnect` 命令：停采样 → 断开 → 记住自动恢复意图（§6.2）。
     * @details 若断开前在采样则 resume_pending_ 置位，供下次连接自动恢复。
     */
    void DisconnectCommand() {
        const bool was_sampling = DaqRunning() || watching_.load();
        // B2：在 Disconnect 清空 effective_ 之前记录采样会话端点指纹。
        const auto endpoint = CurrentEndpointFingerprint();
        StopWatch();
        controller_->Disconnect();
        if (was_sampling) {
            resume_pending_ = true;
            resume_endpoint_ = endpoint;
        }
    }

    /**
     * @brief `reconnect` 命令：断开后重新连接，并在需要时自动恢复采样（§6.2）。
     * @details 未连接时等价 connect；连接失败保留 resume_pending_。
     */
    void ReconnectCommand() {
        const bool was_sampling = DaqRunning() || watching_.load();
        // B2：在 Disconnect 清空 effective_ 之前记录采样会话端点指纹。
        const auto endpoint = CurrentEndpointFingerprint();
        StopWatch();
        controller_->Disconnect();
        if (was_sampling) {
            resume_pending_ = true;
            resume_endpoint_ = endpoint;
        }
        if (!controller_->Connect()) return;
        profile_configured_ = false;
        ConsumeAutoResume();
    }

    /**
     * @brief `endpoint [host port]` 命令：查看或更新待生效端点（§7）。
     * @param input 已读到命令名之后的输入流（可能是空参数列表）。
     * @details 修改仅在 Disconnected 状态生效（由 controller_->SetEndpoint 门控）。
     */
    void EndpointCommand(std::istringstream& input) {
        std::vector<std::string> args;
        std::string token;
        while (input >> token) args.push_back(token);
        if (args.empty()) {
            Say("连接状态: " + controller_->StatusText());
            const auto& pending = controller_->PendingRequest();
            if (pending.host.has_value() && pending.port.has_value()) {
                Say("待生效端点: " + *pending.host + ":" +
                    std::to_string(*pending.port));
            } else {
                Say("待生效端点: 待嗅探/A2L");
            }
            const auto& effective = controller_->Effective();
            if (effective.has_value()) {
                Say("最近生效端点: " + effective->host + ":" +
                    std::to_string(effective->port) + "（" +
                    (effective->transport == "tcp" ? "TCP" : "UDP") + "）");
            } else {
                Say("最近生效端点: 无");
            }
            Say("修改用法: endpoint <host> <port>（仅未连接时可用）");
            return;
        }
        const auto parsed = calmcar::xcp::tools::ParseEndpointArguments(args);
        if (!parsed.ok) {
            Say("端点参数无效：" + parsed.error);
            return;
        }
        (void)controller_->SetEndpoint(parsed.host, parsed.port);
    }

    bool Execute(const CommandRequest& request) {
        const auto& line = request.text;
        std::istringstream input(line);
        std::string command;
        input >> command;
        if (command.empty()) return true;
        {
            std::lock_guard lock(output_mutex_);
            if (listing_active_) viewport_.FollowBottom(2);
            listing_active_ = false;
        }
        if (command == "__probe__") {
            // 健康探活（§6.4）：仅已连接时执行；GET_STATUS 只读、DAQ 运行中安全。
            if (controller_->IsConnected() && controller_->HasSession()) {
                try {
                    static_cast<void>(controller_->Master().QueryStatus());
                    controller_->RecordProbeSuccess();
                } catch (const std::exception& error) {
                    controller_->RecordProbeFailure(error.what());
                } catch (...) {
                    controller_->RecordProbeFailure("未知探活异常");
                }
            }
            return true;
        }
        if (command == "__link_lost__") {
            // 异常断开清理（§6.4）：先停采样，再释放连接对象并记自动恢复意图。
            const bool was_sampling = DaqRunning() || watching_.load();
            // B2：在 ReleaseAfterLoss 清空 effective_ 之前记录采样会话端点指纹。
            const auto endpoint = CurrentEndpointFingerprint();
            StopWatch();
            controller_->ReleaseAfterLoss();
            if (was_sampling) {
                resume_pending_ = true;
                resume_endpoint_ = endpoint;
            }
            return true;
        }
        if (command == "connect") {
            ConnectCommand();
            return true;
        }
        if (command == "disconnect") {
            DisconnectCommand();
            return true;
        }
        if (command == "reconnect") {
            ReconnectCommand();
            return true;
        }
        if (command == "endpoint") {
            EndpointCommand(input);
            return true;
        }
        if (command == "quit" || command == "exit") return false;
        if (command == "previewread") {
            if (!request.preview_read_symbol)
                Say("预览单次读取参数无效。");
            else
                ReadPreviewOnce(*request.preview_read_symbol);
        } else if (command == "find") {
            std::string pattern;
            input >> pattern;
            FindPreviewCandidates(pattern.empty() ? "*" : pattern,
                                  request.preview_revision);
        } else if (command == "calwrite") {
            if (!request.calibration)
                Say("标定表单参数无效。");
            else
                Write(request.calibration->name, request.target,
                      request.calibration, request.element_index);
        } else if (command == "calread") {
            if (!request.calibration)
                Say("标定表单参数无效。");
            else
                ReadCalibration(*request.calibration, request.element_index);
        } else if (command == "calmark") {
            std::string name;
            input >> name;
            CalibrationMark(name);
        } else if (command == "calunmark") {
            std::string name;
            input >> name;
            CalibrationUnmark(name);
        } else if (command == "callist") {
            CalibrationList();
        } else if (command == "save") {
            std::string target;
            input >> target;
            Save(target);
        } else if (command == "help") {
            PrintHelp();
        } else if (command == "list") {
            std::string pattern;
            input >> pattern;
            List(pattern);
        } else if (command == "more") {
            ShowPage(false);
        } else if (command == "info") {
            std::string name;
            input >> name;
            Info(name);
        } else if (command == "remove") {
            std::string name;
            input >> name;
            Remove(name);
        } else if (command == "read") {
            std::string name;
            input >> name;
            Read(name);
        } else if (command == "watch") {
            StartWatch();
        } else if (command == "stop") {
            StopWatch();
        } else if (command == "record") {
            RecordCommand(input);
        } else if (command == "write") {
            std::string name, physical;
            input >> name >> physical;
            Write(name, physical);
        } else {
            Say("未知命令；输入 help 查看用法。");
        }
        return true;
    }

    void PrintHelp() const {
        Say("命令：list [pattern|all] | more | info <name> | remove <name> "
            "| read <name> | watch | stop | write <name> <value> | find "
            "[pattern] | quit；观测目录 Enter 只读详情、F6 切换观测成员；"
            "观测名单 Enter 展开/单次读取；F8 观测启停（运行中→停止，否则→"
            "启动），F7 进入命令、Esc 返回预览。");
        Say("连接：connect 建立连接 | disconnect 断开（保留名单/配置）| "
            "reconnect 断开重连 | endpoint [host port] 查看/修改待生效端点"
            "（仅未连接时可改）；F9 连接/重连，F10 断开。");
        Say("工程配置：calmark <name> 登记标定对象（只登记不写入）、"
            "calunmark <name> 取消登记、callist 查看标定名单、"
            "save [path] 保存工程配置文件（缺省存到可执行文件目录）。");
        Say("可标定目录：Enter 只读详情、F6 在标定名单登记/取消登记。"
            "标定名单：F2 切到「标定」查看已登记名单；Enter/F4 打开标定表单，"
            "Del 移出名单，F6 切换观测，F3 只读详情。");
        Say("mode=" + options_.mode +
            (options_.mode == "poll"
                 ? "；watch 按目标周期 " +
                       std::to_string(options_.interval.count()) +
                       " ms 主动读取。"
                 : "；watch 使用事件驱动 DAQ，DTO 布局按从站取证自动选择。"));
        Say("DAQ 只支持唯一 FIXED_EVENT_LIST 的 MEASUREMENT；运行中禁止 "
            "read/write 和修改观测集合。stop + Enter 停止。");
        Say("录制（仅 DAQ 模式）：record start <path> 采样中开始 MCAP 录制"
            "（路径原样、不覆盖已存在文件、队满丢最旧帧）| record stop 停止并"
            "报告统计 | record status 查看录制状态。");
    }

    /**
     * @brief `record start|stop|status` 命令分发（设计 §5）。
     * @param input 已读走命令名的输入流。
     * @details 仅 DAQ 模式支持；start 另需 DAQ 正在运行。
     */
    void RecordCommand(std::istringstream& input) {
        std::string sub;
        input >> sub;
        if (sub == "start") {
            std::string path;
            input >> path;
            RecordStart(path);
        } else if (sub == "stop") {
            RecordStop();
        } else if (sub == "status") {
            RecordStatus();
        } else {
            Say("用法：record start <path> | record stop | record status"
                "（需 DAQ 模式且采样中；路径原样、不覆盖已存在文件）。");
        }
    }

    /**
     * @brief `record start <path>`：构建录制描述并打开 MCAP 录制器。
     * @param path 目标 .mcap 路径（相对 cwd 原样使用；不建目录、不补扩展名）。
     * @details 前置：DAQ 模式且 DAQ 运行中；重复 start 拒绝。变量元数据由
     *          watched_ 逐个 database_.Find + ResolveDaqEventCandidate +
     *          events_ 匹配解析（设计 §4.2）；任一变量解析失败则整体中止
     *          （fail-closed，不允许缺元数据录制）。
     */
    void RecordStart(const std::string& path) {
        if (options_.mode != "daq") {
            Say("record 仅支持 DAQ 模式（当前 mode=" + options_.mode + "）。");
            return;
        }
        if (!DaqRunning()) {
            Say("DAQ 未在运行；请先 watch 开始采样，再 record start。");
            return;
        }
        if (path.empty()) {
            Say("用法：record start <path>（路径原样、不覆盖已存在文件）。");
            return;
        }
        {
            std::lock_guard lock(recorder_mutex_);
            if (recorder_) {
                Say("已在录制：" + recorder_path_ +
                    "；请先 record stop 停止当前录制。");
                return;
            }
        }
        std::vector<std::string> names;
        {
            std::lock_guard lock(watched_mutex_);
            names = watched_;
        }
        if (names.empty()) {
            Say("观测列表为空；无法构建录制元数据。");
            return;
        }
        calmcar::xcp::tools::RecorderDescription description;
        description.endpoint = CurrentEndpointDescription();
        description.a2l_path = options_.a2l_path;
        description.session_json = BuildSessionFactsJson();
        // A2L 附件：读原文；失败或空则留空（录制器跳过附件，metadata 注明）。
        if (!options_.a2l_path.empty()) {
            std::ifstream file(options_.a2l_path, std::ios::binary);
            if (file) {
                std::ostringstream buffer;
                buffer << file.rdbuf();
                description.a2l_attachment = buffer.str();
            }
            if (description.a2l_attachment.empty()) {
                Say("A2L 文件读取失败或为空；本次录制不含 A2L 附件：" +
                    options_.a2l_path);
            }
        }
        for (const auto& name : names) {
            const auto found = database_.Find(name);
            if (!found.HasValue()) {
                Say(name + " | A2L 查找失败，无法构建录制元数据：" +
                    found.ErrorInfo().message);
                return;
            }
            const auto& symbol = found.Value();
            const auto candidate =
                calmcar::xcp::tools::ResolveDaqEventCandidate(symbol);
            if (candidate.channels.empty()) {
                Say(name + " | " + candidate.error);
                return;
            }
            const auto event = std::find_if(
                events_.begin(), events_.end(), [&](const auto& item) {
                    return item.channel == candidate.channels.front();
                });
            if (event == events_.end()) {
                Say(name + " | A2L 缺少对应 EVENT_CHANNEL 元数据；无法录制。");
                return;
            }
            calmcar::xcp::tools::RecordedVariableMeta meta;
            meta.name = name;
            meta.module_name = symbol.module_name;
            meta.description = symbol.description;
            meta.address = symbol.xcp_address;
            meta.address_extension = symbol.address_extension;
            meta.data_type =
                calmcar::xcp::tools::AsamDataTypeName(symbol.data_type);
            meta.element_size_bytes = symbol.element_size_bytes;
            meta.dimensions.reserve(symbol.dimensions.size());
            for (const auto& dimension : symbol.dimensions) {
                meta.dimensions.push_back(dimension.extent);
            }
            meta.byte_order =
                symbol.byte_order == calmcar::xcp::a2l::ByteOrder::MsbFirst
                    ? "MsbFirst"
                    : "MsbLast";
            meta.array_order =
                symbol.array_order == calmcar::xcp::a2l::ArrayOrder::ColumnMajor
                    ? "ColumnMajor"
                    : "RowMajor";
            meta.bit_mask = symbol.bit_mask;
            meta.daq_bit_offset = symbol.daq_bit_offset;
            meta.conversion_json = ConversionToJson(symbol.conversion).dump();
            meta.ref_memory_segment = symbol.ref_memory_segment;
            if (symbol.memory_segment.has_value()) {
                meta.memory_segment_json =
                    MemorySegmentToJson(*symbol.memory_segment).dump();
            }
            meta.have_limit = symbol.have_limit;
            meta.lower_limit = symbol.lower_limit;
            meta.upper_limit = symbol.upper_limit;
            meta.event_channel = event->channel;
            // 事件元数据（设计 §4.1）：填 Channel.metadata 事件归组字段。
            calmcar::xcp::tools::RecordedEventMeta event_meta;
            event_meta.name = event->name;
            event_meta.short_name = event->short_name;
            event_meta.type = event->type;
            event_meta.max_daq_list = event->max_daq_list;
            event_meta.time_cycle = event->time_cycle;
            event_meta.time_unit = event->time_unit;
            description.events.emplace(event->channel,
                                         std::move(event_meta));
            description.variables.emplace(name, std::move(meta));
        }
        auto recorder = std::make_shared<calmcar::xcp::tools::McapRecorder>();
        std::string error;
        if (!recorder->Open(path, description, error)) {
            Say("录制开始失败：" + error);
            return;
        }
        {
            std::lock_guard lock(recorder_mutex_);
            recorder_ = std::move(recorder);
            recorder_path_ = path;
        }
        recorder_pushed_.store(0U, std::memory_order_relaxed);
        Say("录制已开始：" + path);
    }

    /**
     * @brief `record stop`：停止录制并报告统计。
     * @details 未在录制则提示；锁内取走并 reset，锁外 Stop（排空队列、写
     *          summary/footer）后报告写入/丢弃/通道数/错误。
     */
    void RecordStop() {
        std::shared_ptr<calmcar::xcp::tools::McapRecorder> recorder;
        std::string path;
        {
            std::lock_guard lock(recorder_mutex_);
            recorder = std::move(recorder_);
            path = std::move(recorder_path_);
        }
        if (!recorder) {
            Say("当前未在录制；无需停止。");
            return;
        }
        SayRecorderStats(path, recorder->Stop());
    }

    /**
     * @brief `record status`：报告录制状态、路径与实时统计。
     * @details 写入/丢弃/通道统计在 Stop 时才最终确定（录制器接口 §3.2）；
     *          此处报告主侧已交接帧数。若已因写盘错误停止，提示用 record stop
     *          收尾并查看错误。
     */
    void RecordStatus() {
        std::shared_ptr<calmcar::xcp::tools::McapRecorder> recorder;
        std::string path;
        {
            std::lock_guard lock(recorder_mutex_);
            recorder = recorder_;
            path = recorder_path_;
        }
        if (!recorder) {
            Say("当前未在录制（DAQ 模式下 watch 后可 record start <path>）。");
            return;
        }
        const auto pushed = recorder_pushed_.load(std::memory_order_relaxed);
        if (recorder->Running()) {
            Say("录制中：" + path + " | 已推送 " + std::to_string(pushed) +
                " 帧（写入/丢弃/通道统计在 record stop 时报告）。");
        } else {
            Say("录制已因写盘错误停止：" + path + " | 已推送 " +
                std::to_string(pushed) +
                " 帧；请输入 record stop 收尾并查看错误。");
        }
    }

    /**
     * @brief 按固定格式报告录制统计（record stop 与自动收尾共用）。
     * @param path 录制目标路径。
     * @param stats 录制器 Stop 返回的统计。
     */
    void SayRecorderStats(
        const std::string& path,
        const calmcar::xcp::tools::RecorderStats& stats) const {
        std::string text = "录制已停止：" + path + " | 写入 " +
                           std::to_string(stats.frames_written) + " 帧，丢弃 " +
                           std::to_string(stats.frames_dropped) + " 帧，通道 " +
                           std::to_string(stats.channels_created) + " 个";
        if (!stats.last_error.empty()) {
            text += " | 写盘错误：" + stats.last_error;
        }
        Say(text);
    }

    /**
     * @brief 采集会话/运行时 profile 事实 JSON（设计 §5 record start）。
     * @return JSON 文本：CONNECT 协商事实 + DAQ 处理器/分辨率原码事实。
     * @details CONNECT 事实取缓存 GetSessionParameters()（不发包）；
     *          GET_DAQ_PROCESSOR_INFO/GET_DAQ_RESOLUTION_INFO 为只读查询
     *          （DAQ 运行中安全，与 __probe__ 同惯例）；查询失败或不支持时
     *          对应段为 null——只记事实，不猜测。
     */
    [[nodiscard]] std::string BuildSessionFactsJson() const {
        nlohmann::json facts;
        const auto session = controller_->Master().GetSessionParameters();
        facts["max_dto"] = session.connect.max_dto;
        facts["max_cto"] = session.connect.max_cto;
        facts["address_granularity"] =
            static_cast<unsigned>(session.connect.address_granularity);
        facts["byte_order"] =
            session.connect.byte_order == calmcar::xcp::ByteOrder::Motorola
                ? "Motorola"
                : "Intel";
        nlohmann::json processor = nullptr;
        try {
            const auto info = controller_->Master().QueryDaqProcessorInfo();
            if (info.has_value()) {
                processor = nlohmann::json{
                    {"properties", info->properties},
                    {"max_daq", info->max_daq},
                    {"max_event_channel", info->max_event_channel},
                    {"min_daq", info->min_daq},
                    {"key_byte",
                     {{"raw", info->key_byte.raw},
                      {"optimisation_type", info->key_byte.optimisation_type},
                      {"address_extension_mode",
                       info->key_byte.address_extension_mode},
                      {"identification_field_type",
                       info->key_byte.identification_field_type}}}};
            }
        } catch (const std::exception&) {
            // 只读查询失败不阻塞录制：对应段保持 null。
        }
        facts["daq_processor"] = processor;
        nlohmann::json resolution = nullptr;
        try {
            const auto info = controller_->Master().QueryDaqResolutionInfo();
            if (info.has_value()) {
                resolution = nlohmann::json{
                    {"granularity_daq", info->granularity_daq},
                    {"max_odt_entry_size_daq", info->max_odt_entry_size_daq},
                    {"timestamp_ticks", info->timestamp_ticks},
                    {"timestamp_mode",
                     {{"raw", info->timestamp_mode.raw},
                      {"fixed", info->timestamp_mode.fixed},
                      {"size_code", info->timestamp_mode.size_code},
                      {"unit_code", info->timestamp_mode.unit_code}}}};
            }
        } catch (const std::exception&) {
            // 同上：只读查询失败只影响元数据完整度。
        }
        facts["daq_resolution"] = resolution;
        return facts.dump();
    }

    void List(const std::string& pattern) {
        auto count = database_.Count();
        if (!count.HasValue()) {
            Say("A2L Count 失败: " + count.ErrorInfo().message);
            return;
        }
        std::string query = pattern.empty() || pattern == "all" ? "*" : pattern;
        if (query != "*" && query.find_first_of("*?") == std::string::npos) {
            query = "*" + query + "*";
        }
        auto result =
            database_.Search(query, std::max<std::size_t>(1, count.Value()));
        if (!result.HasValue()) {
            Say("A2L Search 失败: " + result.ErrorInfo().message);
            return;
        }
        listing_.clear();
        for (const auto& symbol : result.Value()) {
            if (!options_.module.empty() &&
                symbol.module_name != options_.module)
                continue;
            listing_.push_back({symbol});
        }
        page_ = 0;
        list_all_ = pattern == "all";
        Say("命中 " + std::to_string(listing_.size()) +
            " 个符号；list 不读取实时值。");
        ShowPage(list_all_);
    }

    void ShowPage(bool all) {
        constexpr std::size_t kPageSize = 40;
        if (listing_.empty()) {
            Say("没有可显示的结果；先执行 list [pattern|all]。");
            return;
        }
        const std::size_t end =
            all ? listing_.size()
                : std::min(listing_.size(), page_ + kPageSize);
        std::vector<std::string> full_listing;
        if (all) {
            full_listing.reserve(end - page_ + 2U);
            full_listing.push_back("完整目录 | " +
                                   std::to_string(listing_.size()) +
                                   " 个符号；仅 A2L 元数据，不读取 ECU");
        }
        for (; page_ < end; ++page_) {
            const auto& symbol = listing_[page_].info;
            const auto read_reason =
                calmcar::xcp::tools::SymbolReadUnsupportedReason(symbol);
            const auto write_reason =
                calmcar::xcp::tools::SymbolWriteUnsupportedReason(symbol);
            std::ostringstream row;
            row << QualifiedName(symbol) << " | " << KindName(symbol)
                << " | fixed-event=" << FormatEvents(symbol.daq_event_fixed)
                << " | default-event="
                << FormatEvents(symbol.daq_event_default)
                << " | consistency-event="
                << FormatEvents(symbol.daq_consistency_event)
                << " | event-source="
                << calmcar::xcp::tools::DaqEventSourceName(
                       calmcar::xcp::tools::ResolveDaqEventCandidate(symbol)
                           .source)
                << " | read="
                << (read_reason.empty() ? "候选"
                                        : "不支持(" + read_reason + ")")
                << " | write="
                << (write_reason.empty() ? "候选"
                                         : "不支持(" + write_reason + ")");
            if (all)
                full_listing.push_back(row.str());
            else
                Say(row.str());
        }
        if (all) {
            full_listing.push_back("列表结束。");
            {
                std::lock_guard lock(output_mutex_);
                listing_rows_ = std::move(full_listing);
                listing_active_ = true;
                viewport_.ResetToTop(2);
            }
            if (screen_) screen_->PostEvent(ftxui::Event::Custom);
        } else if (page_ < listing_.size()) {
            Say("还有结果；输入 more 翻页。");
        } else {
            Say("列表结束。");
        }
    }

    void Info(const std::string& name) {
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto& s = found.Value();
        std::ostringstream out;
        out << QualifiedName(s) << " | " << KindName(s) << " | address=0x"
            << std::hex << s.xcp_address << " ext=" << std::dec
            << static_cast<unsigned>(s.address_extension)
            << " bytes=" << static_cast<unsigned>(s.element_size_bytes)
            << " unit=" << s.conversion.unit
            << " fixed-event=" << FormatEvents(s.daq_event_fixed)
            << " default-event=" << FormatEvents(s.daq_event_default)
            << " available-event=" << FormatEvents(s.daq_event_available)
            << " consistency-event="
            << FormatEvents(s.daq_consistency_event)
            << " event-source="
            << calmcar::xcp::tools::DaqEventSourceName(
                   calmcar::xcp::tools::ResolveDaqEventCandidate(s).source)
            << " read="
            << (calmcar::xcp::tools::SymbolReadUnsupportedReason(s).empty()
                    ? "候选"
                    : calmcar::xcp::tools::SymbolReadUnsupportedReason(s))
            << " write="
            << (calmcar::xcp::tools::SymbolWriteUnsupportedReason(s).empty()
                    ? "候选"
                    : calmcar::xcp::tools::SymbolWriteUnsupportedReason(s));
        Say(out.str());
    }

    /** @brief 按采样模式检查A2L静态观测资格；DAQ还需固定事件信息。 */
    std::string ObservationUnsupportedReason(const SymbolInfo& symbol) const {
        if (options_.mode == "daq") {
            std::vector<std::uint16_t> available_events;
            available_events.reserve(events_.size());
            for (const auto& event : events_)
                available_events.push_back(event.channel);
            return calmcar::xcp::tools::SymbolDaqObservationUnsupportedReason(
                symbol, available_events, true);
        }
        if (symbol.dimensions.empty())
            return calmcar::xcp::tools::SymbolReadUnsupportedReason(symbol);
        if (symbol.kind == SymbolKind::Measurement)
            return calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(
                symbol);
        return calmcar::xcp::tools::SymbolReadUnsupportedReason(symbol);
    }

    /** @brief 检查停止采样时展开行的一次性读取资格。 */
    std::string PreviewReadUnsupportedReason(const SymbolInfo& symbol) const {
        if (symbol.dimensions.empty())
            return calmcar::xcp::tools::SymbolReadUnsupportedReason(symbol);
        if (symbol.kind != SymbolKind::Measurement)
            return "单次数组读取仅支持MEASUREMENT";
        return calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(symbol);
    }

    void Add(const std::string& name) {
        if (DaqRunning()) {
            Say("DAQ 运行期间不能修改观测集；请先 stop。");
            return;
        }
        if (name.empty()) {
            Say("请先在变量列表中选择变量，再按 F6 加入观测。");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        if (!ObservationUnsupportedReason(found.Value()).empty()) {
            Say("不能观测: " + ObservationUnsupportedReason(found.Value()));
            return;
        }
        auto canonical = QualifiedName(found.Value());
        bool added = false;
        {
            std::lock_guard lock(watched_mutex_);
            if (std::find(watched_.begin(), watched_.end(), canonical) ==
                watched_.end()) {
                watched_.push_back(canonical);
                added = true;
            }
        }
        if (added) {
            RecordObservationPending(canonical);
            RequestPreviewRefresh(canonical, true);
        }
        // 事件来源标注：FIXED 是 ECU 指定的分配，工具没得选；DEFAULT 规范允许
        // 工具改动、CONSISTENCY 是"无 DEFAULT 时的默认分配"，两者都必须让现场
        // 知道"这条观测用的是 ECU/A2L 声明的分配，工具未改动"。
        const auto event_candidate =
            calmcar::xcp::tools::ResolveDaqEventCandidate(found.Value());
        std::string message = "已加入观测: " + canonical;
        if (options_.mode == "daq" &&
            event_candidate.source != calmcar::xcp::tools::DaqEventSource::Fixed &&
            event_candidate.source !=
                calmcar::xcp::tools::DaqEventSource::None) {
            const char* origin =
                event_candidate.source ==
                        calmcar::xcp::tools::DaqEventSource::Default
                    ? "A2L 默认事件"
                    : "A2L 一致性事件";
            message += "（事件通道 " +
                       std::to_string(event_candidate.channels.front()) + "，来自 " +
                       origin + "，工具未改动）";
        }
        Say(message);
    }

    void Remove(const std::string& name) {
        if (DaqRunning()) {
            Say("DAQ 运行期间不能修改观测集；请先 stop。");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto canonical = QualifiedName(found.Value());
        bool removed = false;
        {
            std::lock_guard lock(watched_mutex_);
            const auto old_size = watched_.size();
            std::erase(watched_, canonical);
            removed = old_size != watched_.size();
        }
        if (removed) {
            // 取消采样不删除最后一次成功读数；变量预览仍保留历史值。
            RequestPreviewRefresh(canonical, true);
        }
        Say(removed ? "已移除: " + canonical : "该变量不在观测列表。");
    }

    /**
     * @brief 把一个可写符号登记进标定名单（只登记，不写 ECU）
     * @param name 变量名（可带或不带模块前缀）
     * @details 准入条件是"该符号可以作为标定量"：必须是可写符号。这里刻意
     *          复用 `SymbolWriteUnsupportedReason()` 而不是另起一套规则，
     *          以保证"能 calmark 的量"与"能 calwrite 的量"口径一致。
     */
    void CalibrationMark(const std::string& name) {
        if (name.empty()) {
            Say("请指定要标定的变量名，例如：calmark EngineSpeed。");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto& symbol = found.Value();
        const auto reason = calmcar::xcp::tools::SymbolWriteUnsupportedReason(symbol);
        if (!reason.empty()) {
            Say("不能作为标定对象: " + reason);
            return;
        }
        const auto canonical = QualifiedName(symbol);
        bool added = false;
        {
            std::lock_guard lock(calibrate_mutex_);
            if (std::find(calibrate_names_.begin(), calibrate_names_.end(),
                          canonical) == calibrate_names_.end()) {
                calibrate_names_.push_back(canonical);
                added = true;
            }
        }
        Say(added ? "已登记标定对象: " + canonical
                  : "该变量已在标定名单: " + canonical);
        if (added) {
            // B1 修复：目录（视图 2）与标定名单（视图 3）的重建都经 Post 投递到
            // UI 线程，worker 线程不再直接触碰 catalog_labels_/current_layout_。
            RequestCalibrationViewRefresh();
        }
    }

    /**
     * @brief 从标定名单中移除一个符号
     * @param name 变量名（可带或不带模块前缀）
     */
    void CalibrationUnmark(const std::string& name) {
        if (name.empty()) {
            Say("请指定要取消登记的变量名，例如：calunmark EngineSpeed。");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto canonical = QualifiedName(found.Value());
        bool removed = false;
        {
            std::lock_guard lock(calibrate_mutex_);
            const auto old_size = calibrate_names_.size();
            std::erase(calibrate_names_, canonical);
            removed = old_size != calibrate_names_.size();
        }
        Say(removed ? "已取消标定对象: " + canonical
                    : "该变量不在标定名单: " + canonical);
        if (removed) {
            // B1 修复：与登记路径一致，目录与标定名单重建都经 Post 投递到 UI 线程。
            RequestCalibrationViewRefresh();
        }
    }

    /** @brief 列出当前标定名单（按登记顺序）。 */
    void CalibrationList() {
        std::vector<std::string> snapshot;
        {
            std::lock_guard lock(calibrate_mutex_);
            snapshot = calibrate_names_;
        }
        if (snapshot.empty()) {
            Say("标定名单为空；用 calmark <name> 登记。");
            return;
        }
        Say("标定名单（" + std::to_string(snapshot.size()) +
            " 项，仅登记不写入 ECU）：");
        for (const auto& name : snapshot) Say("  " + name);
    }

    /**
     * @brief 把当前生效的配置保存为工程配置文件
     * @param path 目标路径；为空时用 `DefaultProjectFilePath()` 推导
     * @details 保存的是**本次实际生效**的配置：
     *          - 连接字段来自 `options_.transport_request`，它已经在
     *            `ResolveTransportSelection()` 之后回填了 A2L 提供的端点；
     *          - `observe` 取 `WatchedSnapshot()`，`calibrate` 取
     *            `CalibrateSnapshot()`，两者都以 `模块::名字` 规范名落盘。
     *          DAQ 运行期间拒绝保存：此时 `watched_` 正被采样流程使用，
     *          而且"保存一份正在变的观测集"也没有确定的语义。
     */
    void Save(const std::string& path) {
        if (DaqRunning()) {
            Say("DAQ 运行期间不能保存工程配置；请先 stop。");
            return;
        }
        auto target = path.empty()
                          ? calmcar::xcp::tools::DefaultProjectFilePath(
                                options_.a2l_path)
                          : std::filesystem::path(path);
        if (target.empty()) {
            Say("无法推导默认保存路径（A2L 路径为空）；请用 save <path> 指定。");
            return;
        }
        // 保存的是**运行时实际生效值**：连接段取自 controller_->Effective()
        // （Connect() 成功后由连接控制器组装），它记录了嗅探胜出的 Wire Profile、
        // 实际对齐位宽与有权威证据的 PL/TL 版本。
        // 退化路径：若尚未连上（save 是离线可用命令），退回用户输入的待生效
        // 请求（控制器 pending_request_），此时版本号必然为 null。
        calmcar::xcp::tools::ProjectFile file;
        file.a2l_path = options_.a2l_path;
        file.observe = WatchedSnapshot();
        file.calibrate = CalibrateSnapshot();
        file.session.mode = options_.mode;
        file.session.interval_ms =
            options_.mode == "poll"
                ? std::optional<std::uint64_t>(
                      static_cast<std::uint64_t>(options_.interval.count()))
                : std::nullopt;
        if (!options_.module.empty()) file.session.module = options_.module;
        // 只读来源标记：本文件由 TUI 在已连接的运行态写出，版本号/对齐都是
        // 实际生效值，因此标记为 `runtime`，供人工区分手写文件。
        file.session.config_source = std::string("runtime");
        if (!options_.a2l_snapshot_root.empty()) {
            file.connection.a2l_snapshot_root = options_.a2l_snapshot_root;
        }
        if (controller_->Effective().has_value()) {
            calmcar::xcp::tools::ConnectionFromEffective(
                *controller_->Effective(), file.connection);
        } else {
            calmcar::xcp::tools::ConnectionFromRequest(
                controller_->PendingRequest(), file.connection);
        }
        const auto text = calmcar::xcp::tools::ProjectFileToJson(file);
        std::string error;
        if (!calmcar::xcp::tools::WriteProjectFileAtomically(target, text,
                                                             error)) {
            Say("保存失败: " + error);
            return;
        }
        Say("已保存工程配置: " + target.string() + "（观测 " +
            std::to_string(file.observe.size()) + " 项，标定 " +
            std::to_string(file.calibrate.size()) + " 项）");
    }

    /**
     * @brief 取观测集合快照（供 `save` 落盘）
     * @return 规范名列表副本
     */
    std::vector<std::string> WatchedSnapshot() const {
        std::lock_guard lock(watched_mutex_);
        return watched_;
    }

    /**
     * @brief 取标定名单快照（供 `save` 落盘）
     * @return 规范名列表副本
     */
    std::vector<std::string> CalibrateSnapshot() const {
        std::lock_guard lock(calibrate_mutex_);
        return calibrate_names_;
    }


    /**
     * @brief 连接门控：未连接时输出友好提示并拒绝需要连接的操作（§8.4）。
     * @param action 被拒绝的操作说明（中文短语，如「读取变量」）。
     * @return 已连接且有会话返回 true；否则 Say 提示并返回 false。
     */
    bool RequireConnection(const std::string& action) const {
        if (controller_ != nullptr && controller_->IsConnected() &&
            controller_->HasSession()) {
            return true;
        }
        Say("未连接；无法" + action + "。请先 connect（F9）。");
        return false;
    }

    /** @brief 执行标定表单读取并更新其状态显示。 */
    void ReadCalibration(
        const calmcar::xcp::tools::CalibrationSelection::Snapshot& selection,
        std::optional<std::uint64_t> element_index = std::nullopt) {
        if (!RequireConnection("读取标定值")) return;
        if (!CalibrationSelectionMatches(selection)) {
            Say("标定选择已改变，取消旧读取请求。");
            return;
        }
        // 标定表单读取与 DAQ 并行合法：DAQ 运行期间不再拒绝读取请求。
        auto found = database_.Find(selection.name);
        if (!found.HasValue()) {
            UpdateCalibrationState(selection, "A2L 查找失败", "读取失败");
            RecordObservationFailure(selection.name, "A2L 查找失败",
                                     LocalTimestamp());
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto& symbol = found.Value();
        const auto read_reason =
            element_index.has_value()
                ? calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(symbol)
                : calmcar::xcp::tools::SymbolReadUnsupportedReason(symbol);
        if (!read_reason.empty()) {
            UpdateCalibrationState(selection, "拒绝读取：" + read_reason);
            Say("不支持读取: " + read_reason);
            return;
        }
        if (RequiresElementIndex(symbol) && !element_index.has_value()) {
            UpdateCalibrationState(selection, "需要指定0基元素索引");
            Say("数组/曲线读取需要0基元素索引。");
            return;
        }
        if (element_index.has_value() &&
            (symbol.dimensions.empty() ||
             *element_index >= symbol.dimensions.front().extent)) {
            UpdateCalibrationState(selection, "元素索引超出范围");
            Say("元素索引超出范围。");
            return;
        }
        auto value = ReadPhysical(symbol, element_index);
        const std::string index_label =
            element_index ? "[" + std::to_string(*element_index) + "] " : "";
        if (value) {
            const auto formatted = index_label + PhysicalToString(*value) +
                                   (found.Value().conversion.unit.empty()
                                        ? ""
                                        : " " + found.Value().conversion.unit);
            UpdateCalibrationState(selection, "读取成功", formatted);
            RecordObservationValue(QualifiedName(found.Value()),
                                   index_label + PhysicalToString(*value),
                                   element_index ? "手动元素读取" : "手动读取",
                                   LocalTimestamp());
        } else {
            UpdateCalibrationState(selection, "读取失败；保留最近值");
            RecordObservationFailure(QualifiedName(found.Value()),
                                     "手动读取失败", LocalTimestamp());
        }
        Say(value ? QualifiedName(found.Value()) + " " + index_label + "= " +
                        PhysicalToString(*value) + " " +
                        found.Value().conversion.unit
                  : "读取失败或不支持: " + QualifiedName(found.Value()));
    }

    /** @brief 从展开预览行执行一次性POLL读取，不触碰标定表单。 */
    void ReadPreviewOnce(const std::string& name) {
        if (!RequireConnection("读取变量")) return;
        const auto timestamp = LocalTimestamp();
        if (DaqRunning()) {
            RecordObservationFailure(name, "DAQ运行中；不能执行单次读取。",
                                     timestamp);
            return;
        }
        const auto found = database_.Find(name);
        if (!found.HasValue()) {
            RecordObservationFailure(
                name, "A2L查找失败: " + found.ErrorInfo().message, timestamp);
            return;
        }
        const auto canonical = QualifiedName(found.Value());
        const auto reason = PreviewReadUnsupportedReason(found.Value());
        if (!reason.empty()) {
            RecordObservationFailure(canonical, "读取拒绝: " + reason,
                                     timestamp);
            return;
        }
        if (!found.Value().dimensions.empty()) {
            std::string error;
            const auto values = ReadObservedArray(found.Value(), error, false);
            if (values.has_value()) {
                RecordArrayObservationValue(canonical, std::move(*values),
                                            "单次读取", timestamp, false);
            } else if (!error.empty()) {
                RecordObservationFailure(canonical, error, timestamp);
            }
            return;
        }
        const auto value = ReadPhysical(found.Value());
        if (value.has_value())
            RecordObservationValue(canonical, PhysicalToString(*value),
                                   "单次读取", timestamp);
        else
            RecordObservationFailure(canonical, "单次读取失败", timestamp);
    }

    /** @brief 执行命令行读操作并显示结果。 */
    void Read(const std::string& name) {
        if (!RequireConnection("读取变量")) return;
        if (DaqRunning()) {
            Say("DAQ 运行期间不能手动 read；请先 stop。");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        auto value = ReadPhysical(found.Value());
        const auto canonical = QualifiedName(found.Value());
        if (value) {
            RecordObservationValue(canonical, PhysicalToString(*value),
                                   "命令读取", LocalTimestamp());
        } else {
            RecordObservationFailure(canonical, "命令读取失败",
                                     LocalTimestamp());
        }
        Say(value ? canonical + " = " + PhysicalToString(*value) + " " +
                        found.Value().conversion.unit
                  : "读取失败或不支持: " + canonical);
    }

    std::optional<PhysicalValue> ReadPhysical(
        const SymbolInfo& symbol,
        std::optional<std::uint64_t> element_index = std::nullopt) {
        std::lock_guard command_lock(command_mutex_);
        return ReadPhysicalLocked(symbol, element_index);
    }

    /** @brief 持有XCP命令互斥锁时读取并换算一个标量元素。 */
    std::optional<PhysicalValue> ReadPhysicalLocked(
        const SymbolInfo& symbol, std::optional<std::uint64_t> element_index) {
        const auto session = controller_->Master().GetSessionParameters();
        const auto ag =
            static_cast<std::size_t>(session.connect.address_granularity);
        const auto reason =
            element_index
                ? calmcar::xcp::tools::ElementRangeLayoutUnsupportedReason(
                      symbol, *element_index, 1, ag, session.connect.byte_order)
                : calmcar::xcp::tools::ScalarLayoutUnsupportedReason(
                      symbol, ag, session.connect.byte_order);
        if (!reason.empty()) {
            Say("不支持读取 " + QualifiedName(symbol) + ": " + reason);
            return std::nullopt;
        }
        std::uint64_t address = symbol.xcp_address;
        if (element_index.has_value()) {
            const std::uint64_t stride =
                symbol.dimensions.empty()
                    ? symbol.element_size_bytes
                    : symbol.dimensions.front().byte_stride;
            address += *element_index * stride;
        }
        try {
            Bytes raw = controller_->Master().ReadMemoryBytes(
                static_cast<Address>(address),
                static_cast<AddressExtension>(symbol.address_extension),
                static_cast<ByteCount>(symbol.element_size_bytes));
            auto physical =
                element_index.has_value()
                    ? database_.ToPhysicalElement(QualifiedName(symbol),
                                                  *element_index, raw)
                    : database_.ToPhysical(QualifiedName(symbol), raw);
            if (!physical.HasValue()) {
                Say("物理值换算失败: " + physical.ErrorInfo().message);
                return std::nullopt;
            }
            return physical.Value();
        } catch (const std::exception& e) {
            Say("XCP 读取错误: " + std::string(e.what()));
            return std::nullopt;
        }
    }

    /**
     * @brief 以小块读取一维 MEASUREMENT 数组，全部元素成功后才返回快照。
     * @param symbol 已解析的数组符号
     * @param error 读取/换算失败原因；因停止而取消时保持为空
     * @return 完整物理值数组；中断或任一块失败时返回空
     */
    std::optional<std::vector<std::string>> ReadObservedArray(
        const SymbolInfo& symbol, std::string& error,
        bool require_watched = true) {
        const auto reason =
            calmcar::xcp::tools::SymbolDetailReadUnsupportedReason(symbol);
        if (!reason.empty()) {
            error = "数组布局不支持: " + reason;
            return std::nullopt;
        }
        if (symbol.kind != SymbolKind::Measurement ||
            symbol.dimensions.size() != 1U) {
            error = "数组仅读取一维 MEASUREMENT。";
            return std::nullopt;
        }

        const auto extent = symbol.dimensions.front().extent;
        const auto canonical = QualifiedName(symbol);
        const auto operation = require_watched ? "POLL" : "单次读取";
        const auto cancelled = [this, &canonical, require_watched] {
            if (worker_stop_.load()) return true;
            return require_watched &&
                   (control_cancel_.load() || !watching_.load() ||
                    !IsWatched(canonical));
        };
        std::vector<std::string> values;
        values.reserve(static_cast<std::size_t>(extent));
        for (std::uint64_t start = 0; start < extent; start += kArrayPageSize) {
            if (cancelled()) return std::nullopt;
            const auto page = calmcar::xcp::tools::MakeElementPageRange(
                extent, start, kArrayPageSize);
            if (!page.has_value()) {
                error = std::string(operation) + "数组页范围验证失败。";
                return std::nullopt;
            }
            const auto session = controller_->Master().GetSessionParameters();
            const auto ag =
                static_cast<std::size_t>(session.connect.address_granularity);
            const auto range_reason =
                calmcar::xcp::tools::ElementRangeLayoutUnsupportedReason(
                    symbol, start, page->count, ag, session.connect.byte_order);
            if (!range_reason.empty()) {
                error = std::string(operation) +
                        "数组页布局不支持: " + range_reason;
                return std::nullopt;
            }
            if (symbol.element_size_bytes == 0U ||
                page->count > std::numeric_limits<std::uint64_t>::max() /
                                  symbol.element_size_bytes) {
                error = std::string(operation) + "数组页字节长度溢出。";
                return std::nullopt;
            }
            const auto byte_count = page->count * symbol.element_size_bytes;
            if (byte_count == 0U ||
                byte_count > std::numeric_limits<ByteCount>::max()) {
                error =
                    std::string(operation) + "数组页字节长度超出 XCP 范围。";
                return std::nullopt;
            }
            const auto address = symbol.xcp_address +
                                 start * symbol.dimensions.front().byte_stride;
            Bytes raw;
            try {
                std::lock_guard command_lock(command_mutex_);
                if (cancelled()) return std::nullopt;
                raw = controller_->Master().ReadMemoryBytes(
                    static_cast<Address>(address),
                    static_cast<AddressExtension>(symbol.address_extension),
                    static_cast<ByteCount>(byte_count));
            } catch (const std::exception& exception) {
                if (cancelled()) return std::nullopt;
                error = std::string(operation) +
                        "数组 XCP 读取失败: " + std::string(exception.what());
                return std::nullopt;
            }
            if (cancelled()) return std::nullopt;
            if (raw.size() != byte_count) {
                error = std::string(operation) +
                        "数组 XCP 返回字节数与 A2L 布局不一致。";
                return std::nullopt;
            }
            for (std::uint64_t offset = 0; offset < page->count; ++offset) {
                const auto byte_offset = static_cast<std::size_t>(
                    offset * symbol.element_size_bytes);
                const auto element_begin =
                    raw.begin() + static_cast<std::ptrdiff_t>(byte_offset);
                const auto element_end =
                    element_begin +
                    static_cast<std::ptrdiff_t>(symbol.element_size_bytes);
                const Bytes element(element_begin, element_end);
                const auto index = start + offset;
                const auto physical = database_.ToPhysicalElement(
                    QualifiedName(symbol), index, element);
                if (!physical.HasValue()) {
                    error = std::string(operation) + "数组元素物理换算失败: " +
                            physical.ErrorInfo().message;
                    return std::nullopt;
                }
                values.push_back(PhysicalToString(physical.Value()));
            }
        }
        if (values.size() != extent) {
            error =
                std::string(operation) + "数组快照元素数量与 A2L 维度不一致。";
            return std::nullopt;
        }
        return values;
    }

    /** @brief 在持有XCP命令互斥锁时复核活动页及实时PAGE_PROPERTIES。 */
    std::string CheckCalibrationPageWriteLocked(
        const SymbolInfo& symbol, std::uint8_t* active_page_number) {
        // P2：段页是可选能力。A2L 没有 MEMORY_SEGMENT 时按 0 号段处理，并且只查询
        // A2L 真正声明过的页命令，避免每次写入都换回一个 ERR_CMD_UNKNOWN。
        const bool has_page_facts =
            calmcar::xcp::tools::HasCalibrationPageFacts(symbol);
        if (!has_page_facts &&
            !calibration_page_facts_.declares_get_cal_page &&
            !calibration_page_facts_.declares_get_page_info) {
            // 既无段页事实也无页命令声明：按单页直写，不做页校验。
            return {};
        }
        const std::uint8_t segment_number =
            has_page_facts ? symbol.memory_segment->segment_number : 0U;
        const auto active_page = controller_->Master().GetCalPage(
            calmcar::xcp::CalPageAccessMode::Xcp, segment_number);
        if (!active_page.has_value()) {
            // 有段页事实却查不到活动页属于真问题；无事实时只是"该 ECU 不支持页",
            // 写入权限仍由 ECU 侧 ERR_WRITE_PROTECTED 兜底。
            return has_page_facts ? "无法查询XCP活动页，拒绝写入" : std::string{};
        }
        if (calibration_page_facts_.declares_get_page_info) {
            const auto page_info =
                controller_->Master().GetPageInfo(segment_number, active_page->page);
            if (!page_info.has_value())
                return has_page_facts ? "无法查询XCP PAGE_PROPERTIES，拒绝写入"
                                     : std::string{};
            if (has_page_facts) {
                const std::string reason =
                    calmcar::xcp::tools::CalibrationPageWriteUnsupportedReason(
                        symbol, active_page->page,
                        page_info->properties.xcp_write_access);
                if (!reason.empty()) return reason;
            } else if (page_info->properties.xcp_write_access !=
                       calmcar::xcp::PageAccessType::DontCare) {
                return "Slave 当前 PAGE_PROPERTIES 不允许无条件 XCP 写访问";
            }
        } else if (active_page->page != 0U) {
            // 无法查询 PAGE_PROPERTIES 时，只把"活动页 0（工作页约定）"当作放行依据。
            return "当前活动页为 " + std::to_string(active_page->page) +
                   "，A2L 未声明 GET_PAGE_INFO，无法确认该页允许写入；请先切回工作页";
        }
        if (active_page_number != nullptr) *active_page_number = active_page->page;
        return {};
    }

    /** @brief 线程安全查询当前活动页，仅接受静态/实时DONT_CARE。 */
    std::string CheckCalibrationPageWrite(const SymbolInfo& symbol,
                                          std::uint8_t* active_page_number) {
        std::lock_guard command_lock(command_mutex_);
        return CheckCalibrationPageWriteLocked(symbol, active_page_number);
    }

    void Write(
        const std::string& name, const std::string& value_text,
        std::optional<calmcar::xcp::tools::CalibrationSelection::Snapshot>
            selection = std::nullopt,
        std::optional<std::uint64_t> element_index = std::nullopt) {
        const bool from_calibration_view = selection.has_value();
        if (!RequireConnection("写入变量")) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "未连接；请先 connect（F9）");
            return;
        }
        if (selection && !CalibrationSelectionMatches(*selection)) {
            Say("标定选择已改变，取消旧写入请求。");
            return;
        }
        // 标定写入与 DAQ 并行合法：DAQ 运行期间不再拒绝写入请求。
        if (name.empty() || value_text.empty()) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "目标变量或物理值为空");
            Say("用法: write <module::name> <physical-value>");
            return;
        }
        auto found = database_.Find(name);
        if (!found.HasValue()) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "A2L 查找失败");
            Say("Find 失败: " + found.ErrorInfo().message);
            return;
        }
        const auto symbol = found.Value();
        const auto reason =
            element_index.has_value()
                ? calmcar::xcp::tools::CurvePointWriteUnsupportedReason(
                      symbol, *element_index)
                : calmcar::xcp::tools::SymbolWriteUnsupportedReason(symbol);
        if (!reason.empty()) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "拒绝写入：" + reason);
            Say("拒绝写入: " + reason);
            return;
        }
        PhysicalValue target;
        if (!ParsePhysical(value_text, target)) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "目标值不是有限数值");
            Say("目标值必须是有限数值。");
            return;
        }
        auto encoded =
            element_index.has_value()
                ? database_.FromPhysicalElement(QualifiedName(symbol),
                                                *element_index, target)
                : database_.FromPhysical(QualifiedName(symbol), target);
        if (!encoded.HasValue()) {
            // 把换算层的真实原因（如越出 A2L 限值 B-15）一并写进状态行，
            // 否则界面只剩一句「无法换算或编码」，用户无从判断该改什么。
            if (from_calibration_view)
                UpdateCalibrationState(*selection,
                                       "目标值不可编码：" +
                                           encoded.ErrorInfo().message);
            Say("目标值不可编码: " + encoded.ErrorInfo().message);
            return;
        }
        const auto session = controller_->Master().GetSessionParameters();
        const auto ag =
            static_cast<std::size_t>(session.connect.address_granularity);
        const auto encoded_reason =
            element_index.has_value()
                ? calmcar::xcp::tools::ElementRangeLayoutUnsupportedReason(
                      symbol, *element_index, 1, ag, session.connect.byte_order)
                : calmcar::xcp::tools::EncodedScalarUnsupportedReason(
                      symbol, encoded.Value().size(), ag);
        if (!encoded_reason.empty() ||
            encoded.Value().size() != symbol.element_size_bytes) {
            const std::string safe_reason = encoded_reason.empty()
                                                ? "编码宽度与元素宽度不一致"
                                                : encoded_reason;
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "拒绝写入：" + safe_reason);
            Say(safe_reason + "，拒绝写入。");
            return;
        }
        std::uint8_t preflight_page = 0;
        const std::string page_reason =
            CheckCalibrationPageWrite(symbol, &preflight_page);
        if (!page_reason.empty()) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "拒绝写入：" + page_reason);
            Say("拒绝写入: " + page_reason);
            return;
        }
        auto current = ReadPhysical(symbol, element_index);
        if (!current) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "预读失败，未写入");
            RecordObservationFailure(QualifiedName(symbol), "写入前预读失败",
                                     LocalTimestamp());
            return;
        }
        std::uint8_t post_read_page = 0;
        const std::string post_read_page_reason =
            CheckCalibrationPageWrite(symbol, &post_read_page);
        if (!post_read_page_reason.empty() ||
            post_read_page != preflight_page) {
            const std::string page_failure = post_read_page_reason.empty()
                                                 ? "预读期间XCP活动页发生变化"
                                                 : post_read_page_reason;
            if (from_calibration_view)
                UpdateCalibrationState(*selection, "拒绝写入：" + page_failure);
            RecordObservationFailure(QualifiedName(symbol), page_failure,
                                     LocalTimestamp());
            Say("拒绝写入: " + page_failure);
            return;
        }
        const std::string element_label =
            element_index ? "[" + std::to_string(*element_index) + "] " : "";
        RecordObservationValue(
            QualifiedName(symbol), element_label + PhysicalToString(*current),
            element_index ? "元素写入前预读" : "写入前预读", LocalTimestamp());
        Say("当前值: " + element_label + PhysicalToString(*current) + " " +
            symbol.conversion.unit);
        Say("目标值: " + element_label + PhysicalToString(target) + " " +
            symbol.conversion.unit);
        if (selection)
            UpdateCalibrationState(*selection, "等待确认；写入默认取消",
                                   element_label + PhysicalToString(*current) +
                                       " " + symbol.conversion.unit);
        const auto ticket = Confirm(
            "写入 " + QualifiedName(symbol) + " " + element_label + "| 当前 " +
                PhysicalToString(*current) + " | 目标 " +
                PhysicalToString(target) + " " + symbol.conversion.unit +
                "；A2L read_write 不是 ECU 许可。",
            selection.has_value());
        if (!ticket) {
            if (selection)
                UpdateCalibrationState(*selection, "已取消，未发送写入命令");
            Say("已取消写入。");
            return;
        }
        std::uint64_t write_address = symbol.xcp_address;
        if (element_index.has_value()) {
            const std::uint64_t stride =
                symbol.dimensions.empty()
                    ? symbol.element_size_bytes
                    : symbol.dimensions.front().byte_stride;
            write_address += *element_index * stride;
        }
        try {
            std::optional<PhysicalValue> actual;
            std::string dispatch_failure;
            std::string readback_failure;
            {
                std::lock_guard command_lock(command_mutex_);
                // 标定写入不再受 DAQ 运行状态限制：DAQ 与标定共用同一标定页
                // 与命令写入流程，二者可安全并行。此处只保留代际校验，防止
                // 用户在确认期间切换变量后仍把旧目标写进 ECU。
                if (selection && !CalibrationSelectionMatches(*selection)) {
                    static_cast<void>(
                        confirmation_gate_.CancelBeforeDispatch());
                    dispatch_failure = "确认许可已失效或变量选择已变化";
                } else {
                    std::uint8_t dispatch_page = 0;
                    dispatch_failure =
                        CheckCalibrationPageWriteLocked(symbol, &dispatch_page);
                    if (dispatch_failure.empty() &&
                        dispatch_page != preflight_page)
                        dispatch_failure = "确认期间XCP活动页发生变化";
                    if (!dispatch_failure.empty()) {
                        static_cast<void>(
                            confirmation_gate_.CancelBeforeDispatch());
                    } else if (!calmcar::xcp::tools::SendIfConfirmed(
                                   confirmation_gate_, *ticket, control_cancel_,
                                   [&] {
                                       controller_->Master().WriteMemoryBytes(
                                           static_cast<Address>(write_address),
                                           static_cast<AddressExtension>(
                                               symbol.address_extension),
                                           encoded.Value());
                                   })) {
                        dispatch_failure = "确认许可已撤销，未发送写入命令";
                    }
                }

                if (dispatch_failure.empty()) {
                    std::uint8_t before_readback_page = 0;
                    readback_failure = CheckCalibrationPageWriteLocked(
                        symbol, &before_readback_page);
                    if (readback_failure.empty() &&
                        before_readback_page != preflight_page)
                        readback_failure = "写入后XCP活动页发生变化";
                    if (readback_failure.empty()) {
                        actual = ReadPhysicalLocked(symbol, element_index);
                        std::uint8_t after_readback_page = 0;
                        readback_failure = CheckCalibrationPageWriteLocked(
                            symbol, &after_readback_page);
                        if (readback_failure.empty() &&
                            after_readback_page != preflight_page) {
                            actual.reset();
                            readback_failure =
                                "回读期间XCP活动页发生变化，实际值未知";
                        }
                    }
                }
            }
            if (!dispatch_failure.empty()) {
                if (from_calibration_view)
                    UpdateCalibrationState(*selection,
                                           "未发送写入：" + dispatch_failure);
                Say("未发送写入: " + dispatch_failure);
                return;
            }
            if (actual) {
                RecordObservationValue(
                    QualifiedName(symbol),
                    element_label + PhysicalToString(*actual),
                    element_index ? "元素写入后回读" : "写入后回读",
                    LocalTimestamp());
            } else {
                RecordObservationFailure(QualifiedName(symbol),
                                         readback_failure.empty()
                                             ? "写入后回读失败；实际值未知"
                                             : readback_failure,
                                         LocalTimestamp());
            }
            if (selection)
                UpdateCalibrationState(*selection,
                                       actual ? "写入命令成功，回读已完成"
                                              : "写入命令成功，但回读失败",
                                       actual ? element_label +
                                                    PhysicalToString(*actual) +
                                                    " " + symbol.conversion.unit
                                              : "回读失败；实际值未知");
            if (actual)
                Say("写入后回读: " + element_label + PhysicalToString(*actual) +
                    " " + symbol.conversion.unit);
            else
                Say("写入命令成功，但回读失败；实际值未知: " +
                    (readback_failure.empty() ? "读取失败" : readback_failure));
        } catch (const std::exception& e) {
            if (from_calibration_view)
                UpdateCalibrationState(*selection,
                                       "写入失败：" + std::string(e.what()));
            RecordObservationFailure(QualifiedName(symbol),
                                     "写入异常；可能部分修改",
                                     LocalTimestamp());
            Say("XCP 写入被拒绝或失败: " + std::string(e.what()));
        }
    }

    bool DaqRunning() const noexcept { return daq_running_.load(); }

    /** @brief 在sample与采样集合的统一锁顺序下更新仍在采样的值。 */
    void RecordWatchedObservationValue(const std::string& name,
                                       const std::string& value,
                                       const std::string& status,
                                       const std::string& timestamp) {
        {
            std::lock_guard output_lock(output_mutex_);
            std::lock_guard watched_lock(watched_mutex_);
            if (std::find(watched_.begin(), watched_.end(), name) ==
                watched_.end())
                return;
            observation_model_.UpdateValue(name, value, status, timestamp);
        }
        RequestPreviewRefresh(name);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 原子发布完整数组快照，并可为POLL复核观测集合。 */
    void RecordArrayObservationValue(const std::string& name,
                                     std::vector<std::string> values,
                                     const std::string& status,
                                     const std::string& timestamp,
                                     bool require_watched) {
        {
            std::lock_guard output_lock(output_mutex_);
            if (require_watched) {
                std::lock_guard watched_lock(watched_mutex_);
                if (std::find(watched_.begin(), watched_.end(), name) ==
                    watched_.end())
                    return;
            }
            observation_model_.UpdateArrayValue(name, std::move(values), status,
                                                timestamp);
        }
        RequestPreviewRefresh(name);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 只为仍在采样的变量登记失败，不覆盖最近成功值。 */
    void RecordWatchedObservationFailure(const std::string& name,
                                         const std::string& status,
                                         const std::string& timestamp) {
        {
            std::lock_guard output_lock(output_mutex_);
            std::lock_guard watched_lock(watched_mutex_);
            if (std::find(watched_.begin(), watched_.end(), name) ==
                watched_.end())
                return;
            observation_model_.MarkFailure(name, status, timestamp);
        }
        RequestPreviewRefresh(name);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /** @brief 在观测集合锁内检查规范变量是否仍被选择。 */
    bool IsWatched(const std::string& name) {
        std::lock_guard lock(watched_mutex_);
        return std::find(watched_.begin(), watched_.end(), name) !=
               watched_.end();
    }

    void StartWatch(bool auto_resume = false) {
        if (!RequireConnection("watch")) return;
        if (options_.mode == "daq") {
            StartDaqWatch(auto_resume);
            return;
        }
        if (watching_.load()) {
            Say("轮询已经运行。");
            return;
        }
        bool watch_list_empty = false;
        {
            std::lock_guard lock(watched_mutex_);
            watch_list_empty = watched_.empty();
        }
        if (watch_list_empty) {
            Say("观测列表为空；请在变量列表选择变量后按 F6。");
            return;
        }
        watching_.store(true);
        std::vector<std::string> current_watch;
        {
            std::lock_guard lock(watched_mutex_);
            current_watch = watched_;
        }
        for (const auto& name : current_watch) RecordObservationPending(name);
        watch_thread_ = std::thread([this] {
            Say("轮询已启动；输入 stop 并按 Enter 停止。");
            while (watching_.load()) {
                const auto cycle_start = std::chrono::steady_clock::now();
                std::vector<std::string> current_watch;
                {
                    std::lock_guard lock(watched_mutex_);
                    current_watch = watched_;
                }
                for (const auto& name : current_watch) {
                    if (!watching_.load()) break;
                    auto found = database_.Find(name);
                    if (!found.HasValue()) {
                        RecordWatchedObservationFailure(name, "A2L符号查找失败",
                                                        LocalTimestamp());
                        continue;
                    }
                    const auto timestamp = LocalTimestamp();
                    if (!found.Value().dimensions.empty()) {
                        std::string error;
                        std::optional<std::vector<std::string>> values;
                        try {
                            values = ReadObservedArray(found.Value(), error);
                        } catch (const std::exception& exception) {
                            error = "POLL 数组读取异常: " +
                                    std::string(exception.what());
                        }
                        if (values.has_value()) {
                            RecordArrayObservationValue(
                                name, std::move(*values), "POLL", timestamp,
                                true);
                        } else if (watching_.load() && IsWatched(name)) {
                            RecordWatchedObservationFailure(
                                name,
                                error.empty() ? "POLL数组读取已取消" : error,
                                timestamp);
                        }
                    } else {
                        auto value = ReadPhysical(found.Value());
                        if (value) {
                            RecordWatchedObservationValue(
                                name, PhysicalToString(*value), "POLL",
                                timestamp);
                        } else {
                            RecordWatchedObservationFailure(
                                name, "POLL读取失败", timestamp);
                        }
                    }
                }
                std::unique_lock lock(wait_mutex_);
                wait_cv_.wait_until(lock, cycle_start + options_.interval,
                                    [this] { return !watching_.load(); });
            }
            Say("轮询已停止。");
        });
        Say("轮询开始（周期目标 " + std::to_string(options_.interval.count()) +
            " ms）。");
    }

    void StartDaqWatch(bool auto_resume = false) {
        if (DaqRunning()) {
            Say("DAQ 已运行。");
            return;
        }
        std::vector<std::string> names;
        {
            std::lock_guard lock(watched_mutex_);
            names = watched_;
        }
        if (names.empty()) {
            Say("观测列表为空；请从变量预览中选择变量并按 F6。");
            return;
        }

        std::vector<DaqEventExpectation> selected_events;
        for (const auto& name : names) {
            auto found = database_.Find(name);
            if (!found.HasValue()) {
                Say(name + " | A2L 查找失败: " + found.ErrorInfo().message);
                return;
            }
            const auto& symbol = found.Value();
            // 与F6和预览列表共用静态准入，运行期配置仍在下方复核。
            const auto reason = ObservationUnsupportedReason(symbol);
            if (!reason.empty()) {
                Say(name + " | DAQ 不支持: " + reason);
                return;
            }
            // 事件来源走统一判定（fixed → default → consistency）；此处
            // ObservationUnsupportedReason 已保证候选合格，这里的兜底分支
            // 只防规则漂移，正常不会命中。
            const auto event_candidate =
                calmcar::xcp::tools::ResolveDaqEventCandidate(symbol);
            if (event_candidate.channels.empty()) {
                Say(name + " | " + event_candidate.error);
                return;
            }
            const auto event = std::find_if(
                events_.begin(), events_.end(), [&](const auto& item) {
                    return item.channel == event_candidate.channels.front();
                });
            if (event == events_.end()) {
                Say(name + " | A2L 缺少对应 EVENT_CHANNEL 元数据。");
                return;
            }
            if (std::none_of(selected_events.begin(), selected_events.end(),
                             [&](const auto& item) {
                                 return item.channel == event->channel;
                             }))
                selected_events.push_back(*event);
        }

        const auto session = controller_->Master().GetSessionParameters();
        std::size_t timestamp_bytes = 0;
        std::size_t identification_bytes = 1;
        MeasurementDaqCapabilities daq_entry_capabilities{};
        std::optional<MeasurementRuntimeProfile> runtime_profile;
        {
            // DTO 布局由从站上报的识别字段模式自动决定，无需预先声明厂商。
            auto profile =
                BuildMeasurementRuntimeProfile(controller_->Master(), selected_events);
            if (!profile.HasValue()) {
                const std::string& reason = profile.ErrorInfo().message;
                // 结构化提示：附带从站上报的 DTO 标识与时间戳事实，便于定位。
                std::string facts;
                const auto processor = controller_->Master().QueryDaqProcessorInfo();
                if (processor.has_value()) {
                    facts = "；从站 DAQ_KEY_BYTE=0x" +
                            [&processor] {
                                constexpr char kHex[] = "0123456789ABCDEF";
                                std::uint8_t raw = processor->key_byte.raw;
                                std::string text;
                                text += kHex[(raw >> 4U) & 0x0FU];
                                text += kHex[raw & 0x0FU];
                                return text;
                            }() +
                            "（识别字段模式 " +
                            std::to_string(
                                processor->key_byte.identification_field_type) +
                            "，地址扩展模式 " +
                            std::to_string(
                                processor->key_byte.address_extension_mode) +
                            "）";
                }
                Say("DAQ 能力校验失败: " + reason + facts +
                    "。请核对 A2L 与从站能力后再试。");
                return;
            }
            runtime_profile = profile.Value();
            timestamp_bytes =
                profile.Value().timestamp_unit_ns != 0U ? 4U : 0U;
            identification_bytes = profile.Value().identification_header_bytes;
            daq_entry_capabilities = profile.Value().daq_entry_capabilities;
        }
        MeasurementPlanner planner(measurement_database_,
                                   session.connect.max_dto,
                                   session.connect.address_granularity,
                                   timestamp_bytes, identification_bytes,
                                   daq_entry_capabilities);
        auto planned = planner.Build(names);
        if (!planned.HasValue()) {
            Say("DAQ 本地规划失败: " + planned.ErrorInfo().message);
            return;
        }
        // 规范约束：识别字段为绝对 ODT 号（Absolute PID）时，PID 空间有限，
        // 只支持单一 DAQ list。判据取自已取证的识别字段模式，而非厂商名。
        if (runtime_profile->identification_field_type ==
                IdentificationFieldType::Absolute &&
            planned.Value().daq_lists.size() != 1U) {
            Say("Absolute PID 布局仅支持一个 DAQ list。");
            return;
        }

        std::optional<calmcar::xcp::tools::ConfirmationGate::Ticket> ticket;
        if (auto_resume) {
            // 自动恢复：断开前已授权 FREE_DAQ 且端点指纹一致（B2），不创建确认票据（§6.3）。
            Say("自动恢复采样：重发 FREE_DAQ（断开前已授权，端点 " +
                CurrentEndpointDescription() + "）。");
        } else {
            Say("警告：开始 DAQ 将发送 FREE_DAQ，清除 Slave 当前全部动态 DAQ "
                "配置（不可恢复）。");
            ticket = Confirm(
                "即将 FREE_DAQ 清空 ECU 所有动态 DAQ 配置（不可恢复）；识别字段模式 " +
                std::to_string(static_cast<int>(
                    runtime_profile->identification_field_type)) +
                "（头长 " + std::to_string(identification_bytes) + " 字节），观测变量 " +
                std::to_string(names.size()) +
                " 个。能力查询及布局检查已通过。继续? [Y/N]");
            if (!ticket) {
                Say("已取消；没有发送 FREE_DAQ。");
                return;
            }
        }

        bool samples_pending = false;
        try {
            if (!profile_configured_) {
                ApplyMeasurementRuntimeProfile(controller_->Session(),
                                               *runtime_profile);
                profile_configured_ = true;
            }
            controller_->Session().Clear();
            for (const auto& name : names) controller_->Session().Add(name);
            if (auto_resume) {
                // 自动恢复无确认票据：Prepare 前仍查取消标志。
                if (control_cancel_.load() || worker_stop_.load()) {
                    Say("已收到停止请求；未发送 FREE_DAQ。");
                    return;
                }
                controller_->Session().Prepare();
            } else if (!calmcar::xcp::tools::SendIfConfirmed(
                           confirmation_gate_, *ticket, control_cancel_,
                           [this] { controller_->Session().Prepare(); })) {
                Say("FREE_DAQ 前许可已撤销；未发送破坏性配置命令。");
                return;
            }
            if (control_cancel_.load() || worker_stop_.load()) {
                Say("配置已执行但收到停止请求；不启动 "
                    "DAQ（已发送的命令不可撤销）。");
                return;
            }
            for (const auto& name : names) RecordObservationPending(name);
            samples_pending = true;
            {
                std::lock_guard lock(frame_mutex_);
                frame_queue_.clear();
                frame_output_stop_ = false;
            }
            frame_output_thread_ = std::thread([this] { FrameOutputLoop(); });
            controller_->Session().Start([this](const MeasurementFrame& frame) {
                EnqueueFrame(frame);
                // 录制独立于 UI 的 256 帧有损队列（设计 §3.4）：锁内取
                // shared_ptr 副本、锁外 Push；Stop 后的迟到 Push 被录制器
                // running_ 标志忽略，无悬垂访问。
                std::shared_ptr<calmcar::xcp::tools::McapRecorder> recorder;
                {
                    std::lock_guard lock(recorder_mutex_);
                    recorder = recorder_;
                }
                if (recorder) {
                    recorder->Push(frame);
                    recorder_pushed_.fetch_add(1U, std::memory_order_relaxed);
                }
            });
            daq_running_.store(true);
            Say("DAQ 已启动；输入 stop + Enter 停止。");
        } catch (const std::exception& e) {
            daq_running_.store(false);
            StopFrameOutput();
            if (samples_pending) {
                for (const auto& name : names)
                    RecordObservationFailure(name, "DAQ启动失败",
                                             LocalTimestamp());
            }
            Say("DAQ 启动失败: " + std::string(e.what()));
        }
    }

    void EnqueueFrame(const MeasurementFrame& frame) {
        std::lock_guard lock(frame_mutex_);
        constexpr std::size_t kMaxQueuedFrames = 256;
        if (frame_queue_.size() == kMaxQueuedFrames) frame_queue_.pop_front();
        frame_queue_.push_back(frame);
        frame_cv_.notify_one();
    }

    void FrameOutputLoop() {
        while (true) {
            MeasurementFrame frame;
            {
                std::unique_lock lock(frame_mutex_);
                frame_cv_.wait(lock, [this] {
                    return frame_output_stop_ || !frame_queue_.empty();
                });
                if (frame_queue_.empty() && frame_output_stop_) return;
                frame = std::move(frame_queue_.front());
                frame_queue_.pop_front();
            }
            for (const auto& sample : frame.samples) {
                const auto timestamp = LocalTimestamp();
                std::ostringstream status;
                status << "DAQ list=" << frame.daq_list
                       << " ODT=" << static_cast<unsigned>(frame.odt);
                if (frame.timestamp_valid)
                    status << " t=" << frame.timestamp.count() << "ns";
                else if (frame.timestamp_raw != 0U)
                    status << " timestamp_raw=" << frame.timestamp_raw;
                if (!sample.valid) {
                    RecordWatchedObservationFailure(
                        sample.name, "DAQ样本无效 | " + status.str(),
                        timestamp);
                    continue;
                }
                if (sample.is_array) {
                    // DTO 中的数组按一个样本一次发布；失败时不覆盖此前整批值。
                    std::vector<std::string> values;
                    values.reserve(sample.elements.size());
                    for (const auto& element : sample.elements)
                        values.push_back(PhysicalToString(element));
                    if (values.empty()) {
                        RecordWatchedObservationFailure(
                            sample.name, "DAQ数组样本为空 | " + status.str(),
                            timestamp);
                    } else {
                        RecordArrayObservationValue(sample.name,
                                                    std::move(values),
                                                    status.str(), timestamp,
                                                    true);
                    }
                } else {
                    RecordWatchedObservationValue(
                        sample.name, PhysicalToString(sample.value),
                        status.str(), timestamp);
                }
            }
        }
    }

    void StopFrameOutput() {
        {
            std::lock_guard lock(frame_mutex_);
            frame_output_stop_ = true;
        }
        frame_cv_.notify_all();
        if (frame_output_thread_.joinable()) frame_output_thread_.join();
    }

    /** @brief 只将采样集合标记为停止，手动读取值保持原有状态。 */
    void MarkObservationsStopped() {
        std::vector<std::string> stopped_names;
        {
            std::lock_guard lock(watched_mutex_);
            stopped_names = watched_;
        }
        {
            std::lock_guard lock(output_mutex_);
            for (const auto& name : stopped_names)
                observation_model_.MarkStopped(name);
        }
        RequestPreviewRefresh({}, true);
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    void StopWatch() {
        if (options_.mode == "daq") {
            // 未连接/已断开时没有会话对象（异常断开后也要能安全 stop）。
            const bool has_session = controller_ != nullptr &&
                                     controller_->HasSession();
            const bool session_running =
                has_session && controller_->Session().Running();
            const bool was_running = daq_running_.exchange(false) ||
                                     session_running;
            if (session_running) {
                try {
                    controller_->Session().Stop();
                } catch (const std::exception& e) {
                    Say("DAQ 停止错误: " + std::string(e.what()));
                }
            }
            StopFrameOutput();
            // 录制收尾（设计 §3.4）：锁内取走并 reset，锁外 Stop（排空
            // 队列、写 footer）并报告统计；disconnect/reconnect/异常断连
            // 与析构都经此路径，自动覆盖。
            std::shared_ptr<calmcar::xcp::tools::McapRecorder> recorder;
            std::string record_path;
            {
                std::lock_guard lock(recorder_mutex_);
                recorder = std::move(recorder_);
                record_path = std::move(recorder_path_);
            }
            if (recorder) {
                SayRecorderStats(record_path, recorder->Stop());
            }
            if (was_running) MarkObservationsStopped();
            return;
        }
        if (!watching_.exchange(false)) {
            if (watch_thread_.joinable()) watch_thread_.join();
            return;
        }
        wait_cv_.notify_all();
        if (watch_thread_.joinable()) watch_thread_.join();
        MarkObservationsStopped();
    }

    /** @brief 将命令反馈写入结果与日志面板，并通知界面重绘。 */
    void Say(const std::string& text) const {
        {
            std::lock_guard lock(output_mutex_);
            if (!listing_active_ && result_lines_.Size() == 512U)
                viewport_.EvictFront(1);
            if (log_lines_.Size() == 512U) viewport_.EvictFront(2);
            result_lines_.Append(text);
            log_lines_.Append(text);
        }
        if (screen_) screen_->PostEvent(ftxui::Event::Custom);
    }

    /**
     * @brief 记录一帧界面构建耗时：超阈值逐帧告警，并按固定窗口汇总一次。
     *
     * 只在界面线程调用（渲染器内），因此聚合状态无需加锁。
     * 逐帧写日志本身会显著拖慢界面，故低于阈值的帧只累加计数。
     * @param elapsed_ms 本帧元素构建耗时（毫秒）。
     * @param candidate_count 当前候选符号数量。
     * @param row_count 当前展开后的预览行数。
     */
    void NoteFrameRendered(double elapsed_ms, std::size_t candidate_count,
                           std::size_t row_count) {
        ++frame_perf_frames_;
        frame_perf_total_ms_ += elapsed_ms;
        if (elapsed_ms > frame_perf_max_ms_) frame_perf_max_ms_ = elapsed_ms;
        if (elapsed_ms >= kFramePerfWarnMs) {
            LIBXCP_LOG_WARNING(
                "UI 单帧构建耗时 {:.1f} ms（候选 {} 个 / 展开后 {} 行）",
                elapsed_ms, candidate_count, row_count);
        }
        const auto now = std::chrono::steady_clock::now();
        const double window_seconds =
            std::chrono::duration<double>(now - frame_perf_window_start_).count();
        if (window_seconds < kFramePerfWindowSeconds) return;
        const double average_ms =
            frame_perf_frames_ == 0U
                ? 0.0
                : frame_perf_total_ms_ / static_cast<double>(frame_perf_frames_);
        LIBXCP_LOG_INFO(
            "UI 渲染汇总：近 {:.1f} s 共 {} 帧，均值 {:.1f} ms，峰值 {:.1f} ms"
            "（候选 {} 个 / 展开后 {} 行）",
            window_seconds, frame_perf_frames_, average_ms, frame_perf_max_ms_,
            candidate_count, row_count);
        frame_perf_window_start_ = now;
        frame_perf_frames_ = 0U;
        frame_perf_total_ms_ = 0.0;
        frame_perf_max_ms_ = 0.0;
    }

    const Options& options_;
    const calmcar::xcp::a2l::IA2lDatabase& database_;
    calmcar::xcp::IMeasurementDatabase& measurement_database_;
    /** @brief A2L 声明的标定页命令能力（决定运行时是否查询 GET_CAL_PAGE/GET_PAGE_INFO）。 */
    calmcar::xcp::tools::CalibrationPageFacts calibration_page_facts_;
    std::vector<DaqEventExpectation> events_;
    mutable std::mutex output_mutex_;
    std::mutex command_mutex_;
    mutable std::mutex watched_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    std::atomic<bool> watching_{false};
    std::atomic<bool> daq_running_{false};
    /** @brief 单帧渲染耗时汇总窗口的起点（仅界面线程访问）。 */
    std::chrono::steady_clock::time_point frame_perf_window_start_ =
        std::chrono::steady_clock::now();
    /** @brief 当前汇总窗口内已统计的帧数（仅界面线程访问）。 */
    std::uint64_t frame_perf_frames_{0U};
    /** @brief 当前汇总窗口内的帧耗时总和，毫秒（仅界面线程访问）。 */
    double frame_perf_total_ms_{0.0};
    /** @brief 当前汇总窗口内的单帧耗时峰值，毫秒（仅界面线程访问）。 */
    double frame_perf_max_ms_{0.0};
    bool profile_configured_{false};
    std::thread watch_thread_;
    std::mutex frame_mutex_;
    std::condition_variable frame_cv_;
    std::deque<MeasurementFrame> frame_queue_;
    bool frame_output_stop_{true};
    std::thread frame_output_thread_;
    std::vector<std::string> watched_;

    /**
     * @brief MCAP 录制器（设计 §3.4）；仅录制期间非空。
     * @details 命令线程创建/销毁；DAQ worker 回调在 recorder_mutex_ 锁内取
     *          shared_ptr 副本、锁外 Push，Stop 与 Push 互不阻塞；Stop 后的
     *          迟到 Push 被录制器 running_ 标志忽略，无悬垂访问。
     */
    std::shared_ptr<calmcar::xcp::tools::McapRecorder> recorder_;
    /** @brief 保护 recorder_/recorder_path_（独立于 watched_mutex_）。 */
    std::mutex recorder_mutex_;
    /** @brief 录制目标路径（recorder_mutex_ 保护；status/stop 显示用）。 */
    std::string recorder_path_;
    /** @brief 已推送给录制器的帧数（DAQ worker 递增，status 实时统计）。 */
    std::atomic<std::uint64_t> recorder_pushed_{0U};
    /**
     * @brief 已登记的标定对象规范名（`模块::名字`）。
     * @details 与 `watched_` 并列，但语义完全不同：`watched_` 是会进入采样
     *          （poll 轮询或 DAQ）的变量；`calibrate_names_` 只是"我想标定哪些
     *          量"的名单，不参与采样、也不会被自动写入 ECU。它存在的唯一目的
     *          是让 `save` 能把标定清单写进工程配置文件。
     *          运行期不做采样，因此 DAQ 运行期间也允许增删。
     */
    std::vector<std::string> calibrate_names_;
    /** @brief 保护 `calibrate_names_` 的互斥量（与 `watched_mutex_` 独立）。 */
    mutable std::mutex calibrate_mutex_;
    std::vector<ListedSymbol> listing_;
    std::size_t page_{0};
    bool list_all_{false};
    mutable calmcar::xcp::tools::PanelViewport viewport_{
        4}; /**< 预览/标定/结果/日志四视图独立滚动窗口；受 output_mutex_ 保护。 */
    std::vector<std::string>
        listing_rows_;           /**< list all 完整、可回看的目录快照。 */
    bool listing_active_{false}; /**< 结果视图当前是否显示完整目录。 */
    calmcar::xcp::tools::CalibrationFormModel
        calibration_form_; /**< 绑定模态详情的选择、草稿、回读及状态。 */
    calmcar::xcp::tools::VariableModalState
        variable_modal_; /**< 当前变量详情或危险确认页面。 */
    std::optional<SymbolInfo>
        modal_symbol_info_;                /**< 模态打开时固定的A2L符号快照。 */
    std::string modal_element_index_text_; /**< 0基数组元素/曲线点索引草稿。 */
    bool modal_visible_{false};            /**< FTXUI模态覆盖层是否显示。 */
    bool calibration_modal_active_{
        false};                         /**< 标定表单是否拥有当前模态状态。 */
    int modal_page_selected_{0};        /**< 详情0、标定1、确认2。 */
    TuiLayoutMetrics current_layout_{}; /**< UI线程计算的最近布局。 */
    std::atomic<bool> terminal_too_small_{
        true}; /**< 尺寸不足时禁止危险操作。 */
    mutable calmcar::xcp::tools::LatestObservationModel observation_model_{
        512}; /**< 按规范符号名保存的最新观测/读取快照。 */
    mutable calmcar::xcp::tools::BoundedLineBuffer result_lines_{
        512}; /**< 命令结果视图的有界显示行。 */
    mutable calmcar::xcp::tools::BoundedLineBuffer log_lines_{
        512};                                 /**< 日志视图的有界显示行。 */
    std::vector<SymbolInfo> preview_symbols_; /**< 当前A2L搜索候选快照。 */
    std::unordered_map<std::string, std::size_t>
        preview_symbol_index_; /**< 规范名到A2L候选快照索引。 */
    std::vector<std::string>
        preview_visible_names_; /**< 当前过滤后的菜单名称。 */
    std::unordered_map<std::string, std::size_t>
        preview_visible_index_;            /**< 规范名到父预览菜单行号。 */
    std::vector<PreviewRow> preview_rows_; /**< 菜单行到符号/元素的映射。 */
    calmcar::xcp::tools::WindowedMenu*
        preview_menu_typed_{nullptr}; /**< 虚拟菜单裸指针，仅界面线程使用。 */
    calmcar::xcp::tools::PreviewRowIndex
        preview_row_index_; /**< 规范名到其全部分行行号的索引，用于增量刷新。 */
    std::unordered_set<std::string>
        expanded_preview_names_; /**< 当前原位展开的符号规范名。 */
    /** @brief 变量预览菜单文本；空结果也用占位行保持焦点。 */
    std::vector<std::string> preview_labels_{"（正在加载A2L变量…）"};
    /**
     * @brief 候选集所属模块名，仅用于状态行展示。
     * @details 列表行只显示变量名，因此模块名不能逐行重复；这里取候选集
     *          中首个模块名（多模块 A2L 场景下--module 会覆盖它）。
     */
    std::string preview_module_name_;
    /** @brief 标定视图的行数据（与 `calibration_view_labels_` 一一对应）。 */
    std::vector<calmcar::xcp::tools::CalibrationViewRow> calibration_view_rows_;
    /** @brief 标定菜单文本；空名单时是一条提示行。 */
    std::vector<std::string> calibration_view_labels_;
    /** @brief 标定菜单当前选中行。 */
    int calibration_view_selected_{0};
    /**
     * @brief 各视图的可聚焦组件，用于 F2 切换后把键盘焦点放到正确位置。
     * @details 在 `Run()` 里创建界面时赋值，之后只读；`Container::Tab` 只把
     *          事件分发给当前 Tab 内的子组件，聚焦落在标签栏之外的组件上会
     *          导致按键丢失。
     */
    ftxui::Component view_menu_;
    /** @brief 变量预览视图组件；用于切回预览时恢复列表焦点。 */
    ftxui::Component preview_menu_focus_;
    /** @brief 预览视图容器（搜索框 + 列表）。 */
    ftxui::Component preview_view_component_;
    /** @brief 观测名单视图容器（只有虚拟菜单一个可聚焦子组件）。 */
    ftxui::Component watched_view_component_;
    /** @brief 观测名单列表组件；用于 F2 切到名单视图时恢复列表焦点。 */
    ftxui::Component watched_menu_focus_;
    /** @brief 标定名单视图组件（只有 Renderer，无内部可聚焦子组件）。 */
    ftxui::Component calibration_view_component_;
    /** @brief 可标定目录视图容器（搜索框 + 目录列表）。 */
    ftxui::Component catalog_view_component_;
    /** @brief 可标定目录列表组件；用于 F2 切到目录视图时恢复列表焦点。 */
    ftxui::Component catalog_menu_focus_;
    /** @brief 命令结果/日志视图组件；两者共用同一滚动面板实现。 */
    ftxui::Component result_log_view_component_;
    /**
     * @brief 标定行文本格式化策略（虚接口，可替换）。
     * @details 抽成抽象接口是为了让单元测试能在不起 FTXUI 的前提下验证
     *          "一行到底长什么样"，界面侧只依赖 `Format()`。
     */
    std::unique_ptr<calmcar::xcp::tools::CalibrationViewFormatter>
        calibration_view_formatter_{
            std::make_unique<calmcar::xcp::tools::DefaultCalibrationViewFormatter>()};
    /** @brief 顶部六视图标签：观测目录 / 观测名单 / 可标定目录 / 标定名单 / 结果 / 日志。 */
    std::vector<std::string> view_labels_{"观测目录", "观测名单", "可标定目录",
                                          "标定名单", "命令结果", "日志"};
    /** @brief 当前搜索候选集中观测变量（MEASUREMENT + 只读特性）数量。 */
    std::size_t observation_symbol_count_{0};
    /** @brief 当前搜索候选集中可标定变量数量。 */
    std::size_t catalog_symbol_count_{0};
    /** @brief 可标定目录虚拟菜单行文本。 */
    std::vector<std::string> catalog_labels_{"（正在加载A2L变量…）"};
    /** @brief 可标定目录当前选中行。 */
    int catalog_selected_{0};
    /** @brief 可标定目录行状态提示。 */
    std::string catalog_status_{"正在加载A2L变量…"};
    /** @brief 目录内符号名 → 行在 `preview_symbols_` 中的索引。 */
    std::unordered_map<std::string, std::size_t> catalog_symbols_index_;
    /** @brief 目录内符号名 → 行号，用于采样增量刷新。 */
    std::unordered_map<std::string, std::size_t> catalog_row_by_name_;
    /** @brief 可标定目录虚拟菜单的裸指针（控件由 FTXUI 持有）。 */
    calmcar::xcp::tools::WindowedMenu* catalog_menu_typed_{nullptr};
    /** @brief 观测名单菜单文本；空名单时是一条提示行。 */
    std::vector<std::string> watched_labels_{"（正在加载A2L变量…）"};
    /** @brief 观测名单当前选中行。 */
    int watched_selected_{0};
    /** @brief 观测名单的行数据（与 `watched_labels_` 一一对应）。 */
    std::vector<PreviewRow> watched_rows_;
    /** @brief 观测名单行索引：规范名到其全部分行行号，用于增量刷新。 */
    calmcar::xcp::tools::PreviewRowIndex watched_row_index_;
    /** @brief 观测名单状态提示（名单规模与采样运行态）。 */
    std::string watched_status_{"正在加载A2L变量…"};
    /** @brief 观测名单虚拟菜单的裸指针（控件由 FTXUI 持有）。 */
    calmcar::xcp::tools::WindowedMenu* watched_menu_typed_{nullptr};
    calmcar::xcp::tools::TuiInputModeState
        input_mode_; /**< 显式预览/命令输入模式及事件隔离。 */
    int view_selected_{0}; /**< 当前选中视图：0=观测目录，1=观测名单，2=可标定目录，3=标定名单，4=结果，5=日志。 */
    int preview_selected_{0};       /**< 当前变量预览菜单行。 */
    std::string preview_filter_;    /**< 当前变量名搜索输入框草稿。 */
    std::string preview_active_filter_; /**< 当前结果使用的实际筛选。 */
    calmcar::xcp::tools::SearchInputRevision
        preview_input_revision_; /**< 防止旧搜索结果覆盖新草稿。 */
    std::optional<PendingPreviewSearchResult>
        pending_preview_search_result_; /**< Modal关闭后应用候选列表快照。 */
    std::string preview_status_{"正在加载A2L变量…"}; /**< 搜索结果/表格提示。 */
    std::mutex preview_refresh_mutex_; /**< 合并后台采样的UI刷新请求。 */
    std::unordered_set<std::string>
        preview_refresh_pending_;     /**< 待更新行名。 */
    bool preview_refresh_all_{false}; /**< 待重建完整变量列表。 */
    std::atomic<bool> preview_refresh_posted_{
        false}; /**< 刷新事件是否已排队。 */
    std::atomic<std::uint64_t> preview_search_generation_{
        0};                    /**< 忽略过期搜索结果。 */
    std::string command_text_; /**< 固定命令输入框内容。 */
    calmcar::xcp::tools::CommandHistory command_history_{
        200}; /**< 最多保留 200 条命令历史。 */
    ftxui::ScreenInteractive* screen_{
        nullptr};                    /**< 当前交互界面，供后台事件唤醒使用。 */
    std::mutex command_queue_mutex_; /**< 串行命令队列互斥量。 */
    std::condition_variable command_cv_;       /**< 命令线程等待通知。 */
    std::deque<CommandRequest> command_queue_; /**< 待执行命令队列。 */
    std::thread command_worker_;               /**< 串行执行命令的后台线程。 */
    std::atomic<bool> worker_stop_{false};     /**< 命令线程停止标志。 */
    std::atomic<bool> control_cancel_{
        false};                       /**< stop/quit 请求已撤销危险操作。 */
    std::string confirmation_prompt_; /**< 当前确认操作的完整提示文本。 */
    std::atomic<bool> worker_busy_{
        false}; /**< 当前是否正在处理一条业务命令。 */
    calmcar::xcp::tools::ConfirmationGate
        confirmation_gate_; /**< 单次危险操作的确认状态。 */
    /** @brief 连接生命周期控制器（状态机 + 对象所有权 + 连接流水线 + 健康监控）。 */
    std::unique_ptr<calmcar::xcp::tools::ConnectionController> controller_;
    /** @brief A2L 桥接对象（寿命覆盖 CliApp；连接流水线取 A2L 传输事实用）。 */
    const calmcar::xcp::a2l::A2lBridge* bridge_{nullptr};
    /** @brief 受控 A2L 快照（可为空；连接流水线做 TCP alignment 原文核对用）。 */
    const calmcar::xcp::TrustedA2lSnapshot* a2l_snapshot_{nullptr};
    /**
     * @brief 断开前是否在采样（下次成功连接自动恢复采样）。
     * @details 主动断开与异常断开都置位；连接成功并消费后清零，失败不丢。
     */
    bool resume_pending_{false};
    /**
     * @brief 采样会话所属端点的指纹（B2 修复；仅 worker 线程访问）。
     * @details 与 resume_pending_ 同时置位/清零：断开时记录采样端点，重连成功后
     *          由 ConsumeAutoResume 与当前生效端点比对，一致才自动恢复采样。
     *          无记录（std::nullopt）时保守不自动恢复。
     */
    std::optional<calmcar::xcp::tools::EndpointFingerprint> resume_endpoint_;
};



}  // namespace

int main(int argc, char** argv) {
    bool help = false;
    std::string error;
    auto options = ParseOptions(argc, argv, help, error);
    if (help) {
        PrintUsage(std::cout);
        return 0;
    }
    if (!options) {
        std::cerr << "参数错误: " << error << '\n';
        PrintUsage(std::cerr);
        return 2;
    }
    // ---- 工程配置文件（-c/--config）：文件提供缺省值，命令行覆盖 -----------
    calmcar::xcp::tools::ProjectFile project_file;
    if (options->config_explicit) {
        if (!calmcar::xcp::tools::LoadProjectFile(
                std::filesystem::path(options->config_path), project_file,
                error)) {
            std::cerr << "读取工程配置文件失败: " << error << '\n';
            return 2;
        }
        if (!MergeProjectFileIntoOptions(*options, project_file, error)) {
            std::cerr << "工程配置文件与命令行冲突: " << error << '\n';
            return 2;
        }
    }
    if (!IsInteractiveTerminal()) {
        std::cerr
            << "xcp_master 交互界面需要交互式终端；当前输入或输出已重定向。\n";
        return 1;
    }

#if LIBXCP_ENABLE_LOG
    calmcar::xcp::internal::ProgramLogSession logging;
    std::string log_error;
    if (!logging.Initialize(argv[0], "tools", log_error)) {
        std::cerr << "日志初始化失败: " << log_error << '\n';
        return 1;
    }
#endif

    // 性能观测：A2L 解析是启动阶段的一次性大开销，耗时随文件规模线性增长。
    const PerfStopwatch load_stopwatch;
    // 受控 A2L 快照：只有 TCP 会用到 A2L 的 alignment 声明，因此仅在 TCP 下
    // 建立快照。SDK 从快照路径解析，避免"校验的和解析的不是同一份字节"。
    std::optional<calmcar::xcp::TrustedA2lSnapshot> a2l_snapshot;
    std::string a2l_load_path = options->a2l_path;
    const bool boot_is_tcp =
        options->transport_request.transport ==
        calmcar::xcp::TransportKind::Tcp;
    const bool transport_kind_explicit =
        options->transport_request.transport_explicit;
    // TCP alignment 证据只在两种启动下可能用到：显式 TCP，以及"传输层尚未
    // 确定"（稍后的双路嗅探可能选中 TCP）。快照一律提前准备好，但**只有
    // 显式 TCP 才从快照解析**——未确定时从原始路径解析，避免让最终走 UDP
    // 的那次启动也承担快照带来的 include 相对路径变化。
    if (boot_is_tcp || !transport_kind_explicit) {
        a2l_snapshot = calmcar::xcp::StageTrustedA2lSnapshot(
            options->a2l_path, options->a2l_snapshot_root);
        if (a2l_snapshot->trusted) {
            if (boot_is_tcp) {
                a2l_load_path = a2l_snapshot->path.string();
                std::cout << "A2L 受控快照: " << a2l_snapshot->reason << '\n';
            }
        } else if (boot_is_tcp) {
            std::cerr << "A2L 受控快照不可信: " << a2l_snapshot->reason
                      << "；本次连接的 TCP alignment 不作为依据。\n";
        }
    }
    auto loaded = A2lBridge::Load(a2l_load_path);
    if (!loaded.HasValue()) {
        std::cerr << "A2L 加载失败: " << loaded.ErrorInfo().message << '\n';
        return 1;
    }
    auto bridge = std::move(loaded).Value();
    const auto* database = bridge->Database();
    if (database == nullptr) {
        std::cerr << "A2L 数据库未就绪。\n";
        return 1;
    }
    auto count = database->Count();
    if (!count.HasValue()) {
        std::cerr << "A2L 符号计数失败: " << count.ErrorInfo().message << '\n';
        return 1;
    }
    std::cout << "A2L 加载成功: " << a2l_load_path << " | " << count.Value()
              << " 个符号\n";
    // 性能日志：把解析耗时、符号总数与文件路径记在一起，便于对比不同 A2L。
    LIBXCP_LOG_INFO("A2L 加载耗时 {:.1f} ms（{} 个符号 / {}）",
                    load_stopwatch.ElapsedMs(), count.Value(),
                    a2l_load_path);
    for (const auto& warning : bridge->ListLoadWarnings()) {
        std::cout << "A2L 告警: " << warning.message << '\n';
    }

    calmcar::xcp::A2lMeasurementDatabase a2l_measurement_database(*database);
    calmcar::xcp::MeasurementEventBindingCandidates event_bindings;
    // 性能观测：启动时的一次全库检索（用于 DAQ 事件绑定），同样是 O(符号数)。
    const PerfStopwatch boot_search_stopwatch;
    auto all_symbols =
        database->Search("*", std::max<std::size_t>(1, count.Value()));
    if (!all_symbols.HasValue()) {
        std::cerr << "A2L DAQ event binding 查询失败: "
                  << all_symbols.ErrorInfo().message << '\n';
        return 1;
    }
    LIBXCP_LOG_INFO("A2L 启动全库检索耗时 {:.1f} ms（命中 {} 个）",
                    boot_search_stopwatch.ElapsedMs(),
                    all_symbols.Value().size());
    for (const auto& symbol : all_symbols.Value()) {
        if (symbol.kind != SymbolKind::Measurement) continue;
        auto& candidates = event_bindings[QualifiedName(symbol)];
        // 与 F6/观测准入共用同一判定：fixed → default → consistency。
        // 两处若各写一套，会出现"准入放行但绑定为空"的自相矛盾状态。
        const auto resolved =
            calmcar::xcp::tools::ResolveDaqEventCandidate(symbol);
        for (const auto channel : resolved.channels)
            candidates.push_back(channel);
    }
    calmcar::xcp::EventBoundMeasurementDatabase event_bound_database(
        a2l_measurement_database, std::move(event_bindings));
    std::vector<DaqEventExpectation> event_metadata;
    if (const auto* xcp_info = bridge->XcpInfo();
        xcp_info != nullptr && !xcp_info->ambiguous) {
        event_metadata.reserve(xcp_info->event_channels.size());
        for (const auto& event : xcp_info->event_channels) {
            event_metadata.push_back(DaqEventExpectation{
                event.name, event.short_name, event.channel_number,
                event.time_cycle, event.time_unit, event.type,
                event.max_daq_list});
        }
    }

    // ---- 标定页能力（P2）-------------------------------------------------
    // 页命令是否可用由 A2L 的 OPTIONAL_CMD 决定：Slave 明确声明不支持的命令
    // 不该在每次写入时再去试探（那会换回一个 ERR_CMD_UNKNOWN 并拖慢确认流程）。
    calmcar::xcp::tools::CalibrationPageFacts calibration_page_facts;
    if (const auto* xcp_info = bridge->XcpInfo(); xcp_info != nullptr) {
        calibration_page_facts =
            calmcar::xcp::tools::MakeCalibrationPageFacts(
                xcp_info->protocol_layer.optional_commands);
    }
    try {
        // 启动离线进入界面：不在启动阶段嗅探/连接（方案 §11）；连接由 F9 或
        // connect 命令发起，由 ConnectionController 统一管理。
        CliApp app(*options, *database, event_bound_database,
                   std::move(event_metadata), calibration_page_facts,
                   bridge.get(), a2l_snapshot ? &*a2l_snapshot : nullptr);
        // 工程配置文件里带来的观测/标定清单：启动时预置（不读写 ECU）。
        if (options->config_explicit) {
            const auto preload_notes = app.PreloadFromProjectFile(
                project_file.observe, project_file.calibrate);
            for (const auto& note : preload_notes) {
                std::cerr << "工程配置: " << note << '\n';
            }
        }
        app.Run();
    } catch (const std::exception& e) {
        LIBXCP_LOG_ERROR("XCP master connection or run failed");
        std::cerr << "XCP 连接/运行失败: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
