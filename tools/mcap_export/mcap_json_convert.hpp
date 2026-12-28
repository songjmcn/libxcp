/**
 * @file mcap_json_convert.hpp
 * @brief xcp-daq-frame 录制 MCAP → Foxglove JSON 编码 MCAP 转换接口。
 *
 * 实现设计文档 §6（code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md）：
 * 把 xcp_master record 命令录制的自定义二进制编码（xcp-daq-frame）MCAP
 * 转为 Foxglove 可直接识别的 JSON 编码 MCAP，输出仅含物理值（精简）。
 * 本头文件不暴露 mcap/nlohmann 类型，核心实现见 mcap_json_convert.cpp。
 */

#ifndef LIBXCP_TOOLS_MCAP_EXPORT_MCAP_JSON_CONVERT_HPP_
#define LIBXCP_TOOLS_MCAP_EXPORT_MCAP_JSON_CONVERT_HPP_

#include <string>

namespace calmcar::xcp::tools {

/**
 * @brief 把 xcp-daq-frame 录制 MCAP 转为 JSON 编码 MCAP（仅物理值）。
 * @param input_path 输入 MCAP 路径（xcp_master 录制产物，相对 cwd 原样使用）。
 * @param output_path 输出 MCAP 路径；已存在则拒绝（fail-closed，不覆盖）。
 * @param error 失败时填中文原因（入口先清空）；成功时不修改。
 * @return 仅当全部 xcp 消息成功转换且输出正常收尾（summary/footer）时
 *         返回 true。
 * @details 转换规则（设计 §6.2）：
 *          - 仅处理 messageEncoding=="xcp-daq-frame" 的 channel；
 *            无任何 xcp channel → 失败。
 *          - 输出 topic/Channel.metadata 不变，messageEncoding=json，
 *            Schema encoding=jsonschema（扁平物理值对象的 JSON Schema）。
 *          - 逐消息解码为 {变量名: 物理值}：标量 number/bool/string，
 *            数组 JSON 数组，invalid 样本 → null；不输出 raw/error/帧头。
 *          - logTime/publishTime/sequence 原样保留。
 *          - 输入 Metadata/Attachment 原样复制（保留溯源）。
 *          - 任一失败（输入非法/解码失败/写盘失败）→ 输出 writer
 *            terminate 截断，不产出带 footer 的半截文件，返回 false。
 *          - 成功时向 stderr 输出统计（channel 数/消息数等）。
 */
[[nodiscard]] bool ConvertXcpMcapToJson(const std::string& input_path,
                                      const std::string& output_path,
                                      std::string& error);

}  // namespace calmcar::xcp::tools

#endif  // LIBXCP_TOOLS_MCAP_EXPORT_MCAP_JSON_CONVERT_HPP_
