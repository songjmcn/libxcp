#ifndef LIBXCP_TOOLS_XCP_MASTER_CLI_OPTIONS_HPP_
#define LIBXCP_TOOLS_XCP_MASTER_CLI_OPTIONS_HPP_

/**
 * @file cli_options.hpp
 * @brief xcp_master 的命令行选项结构。
 * @details 从 main.cpp 抽出为独立头，供连接编排层（ConnectionController）与
 *          命令行解析共用，避免 main.cpp 的匿名命名空间类型无法被复用。
 */

#include <chrono>
#include <cstdint>
#include <string>

#include "libxcp/transport_selection.hpp"

namespace calmcar::xcp::tools {

/**
 * @brief xcp_master 的命令行 / 工程配置合并后的选项快照。
 * @details main() 解析完成后不再修改（`const Options&` 交给
 *          ConnectionController 与 CliApp 使用）；连接期间的可变状态（端点修改、
 *          生效配置）由 ConnectionController 自己的 pending_request_ / effective_
 *          承载。
 */
struct Options {
    std::string a2l_path;
    /**
     * @brief 受控 A2L 快照根目录。
     * @details 为空表示使用"可执行文件目录/tmp"；非空时按用户给定路径校验。
     *          该目录必须只能由本人（及 SYSTEM/管理员）写入，否则快照不可信。
     */
    std::string a2l_snapshot_root;
    std::string host;
    std::uint16_t port{0};
    std::string module;
    std::chrono::milliseconds interval{500};
    std::string mode{"poll"};
    bool interval_explicit{false};

    /**
     * @brief 传输层选择的原始请求（B-T5 §8.1）
     * @details 这里保存的是**用户原样输入**，尚未与 A2L 事实合并。合并由
     *          `calmcar::xcp::ResolveTransportSelection()` 完成，
     *          从而"用户给了什么"与"最终怎么连"可以分开断言。
     */
    calmcar::xcp::TransportSelectionRequest transport_request;

    /**
     * @brief 工程配置文件路径（`-c`/`--config`）。
     * @details 为空表示本次启动未指定工程配置文件。非空时在命令行解析完成
     *          之后立即加载该文件，并按"文件提供缺省值、命令行覆盖"的合并
     *          规则（见计划 §4 的优先级表）得到最终配置。
     */
    std::string config_path;

    /**
     * @brief 是否显式写了 `-c`/`--config`。
     * @details 用于实现"重复指定即报错"，避免后一个参数静默覆盖前一个，
     *          这与 `--tcp-profile` 的既有约定保持一致。
     */
    bool config_explicit{false};

    /** @brief `--interval-ms` 是否由命令行显式给出（覆盖配置文件） */
    bool host_explicit{false};
    /** @brief `--port` 是否由命令行显式给出（覆盖配置文件） */
    bool port_explicit{false};
    /** @brief `--module` 是否由命令行显式给出（覆盖配置文件） */
    bool module_explicit{false};
    /** @brief `--mode` 是否由命令行显式给出（覆盖配置文件） */
    bool mode_explicit{false};
    /** @brief `--transport` 或 `--preset` 是否由命令行显式给出（覆盖配置文件） */
    bool transport_cli_explicit{false};
    /** @brief 任一 `--tcp-profile`/`--packet-alignment`/版本号/`--preset` 是否显式给出 */
    bool transport_detail_explicit{false};
};

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_XCP_MASTER_CLI_OPTIONS_HPP_
