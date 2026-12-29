# ----------------------------------------------------------------------------
# xcp_mcap_export —— 独立命令行转换工具：把 xcp_master 录制的 MCAP
# （xcp-daq-frame 二进制编码）转为 Foxglove 可直接识别的 JSON 编码 MCAP
# （仅物理值，精简输出）。
# 设计：code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md §6。
# 依赖：libxcp 主库（measurement 类型）+ mcap 纯头（mcap::headers）+
# vendor nlohmann/json；不依赖 FTXUI/a2l。
# ----------------------------------------------------------------------------
add_executable(xcp_mcap_export main.cpp mcap_json_convert.cpp)
target_compile_features(xcp_mcap_export PRIVATE cxx_std_20)
# ${PROJECT_SOURCE_DIR}：引用 tools/xcp_master/xcp_daq_frame_codec.hpp 共享编解码器；
# include/vendor/nlohmann_json：vendor 入库的纯头 JSON 库（不走 FetchContent）。
target_include_directories(xcp_mcap_export PRIVATE
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/include
  ${PROJECT_SOURCE_DIR}/include/vendor/nlohmann_json)
target_link_libraries(xcp_mcap_export PRIVATE
  libxcp::libxcp
  mcap::headers)
# 与 xcp_master 先例一致：按 LIBXCP_ENABLE_LOG 开关获得程序日志初始化。
libxcp_configure_program_logging(xcp_mcap_export)

if(MSVC)
  # 源文件含中文注释，显式声明 UTF-8 字符集。
  target_compile_options(xcp_mcap_export PRIVATE /utf-8)
endif()
