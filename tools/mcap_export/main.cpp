/**
 * @file main.cpp
 * @brief xcp_mcap_export 命令行入口（薄 CLI 包装）。
 *
 * 用法：xcp_mcap_export <input.mcap> <output.mcap>
 * 把 xcp_master record 命令录制的 MCAP（xcp-daq-frame 二进制编码）
 * 转为 Foxglove 可直接识别的 JSON 编码 MCAP（仅物理值，精简输出）。
 * 转换规则与失败语义见 mcap_json_convert.hpp（设计文档 §6）。
 * 参数缺失/多余或转换失败 → stderr 中文提示 + 退出码 1；成功退出码 0。
 * 本文件不包含 mcap 头（MCAP_IMPLEMENTATION 仅在 mcap_json_convert.cpp）。
 */

#include <iostream>
#include <string>

#include "mcap_json_convert.hpp"

/**
 * @brief 程序入口：解析两个位置参数并调用转换函数。
 * @param argc 参数个数（期望 3：程序名 + 输入路径 + 输出路径）。
 * @param argv 参数数组（argv[1]=输入 MCAP，argv[2]=输出 MCAP）。
 * @return 成功 0；参数错误或转换失败 1。
 */
int main(int argc, char* argv[]) {
    // 参数校验：恰好两个位置参数，缺失/多余都拒绝并给出用法
    if (argc != 3) {
        std::cerr << "用法: xcp_mcap_export <input.mcap> <output.mcap>\n"
                  << "  把 xcp_master 录制的 MCAP (xcp-daq-frame) 转为 "
                     "Foxglove 可识别的 JSON 编码 MCAP (仅物理值)。\n"
                  << "  输出文件已存在时拒绝覆盖。\n";
        return 1;
    }
    const std::string input_path = argv[1];
    const std::string output_path = argv[2];
    std::string error;
    if (!calmcar::xcp::tools::ConvertXcpMcapToJson(input_path, output_path,
                                                 error)) {
        std::cerr << "转换失败: " << error << "\n";
        return 1;
    }
    // 成功统计已由转换函数输出到 stderr，这里直接返回 0
    return 0;
}
