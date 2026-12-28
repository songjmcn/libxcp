include(FetchContent)

# 仅在构建 xcp_master 时获取固定版本的 FTXUI；不把依赖写入 thirdparty。
# 以普通变量关闭依赖自身的非必需目标，不覆盖用户全局 Cache 配置。
set(FTXUI_BUILD_EXAMPLES OFF)
set(FTXUI_BUILD_DOCS OFF)
set(FTXUI_BUILD_TESTS OFF)
set(FTXUI_ENABLE_INSTALL OFF)
FetchContent_Declare(ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  GIT_TAG f921fad208912747c17d129a8ef75ec7624b6eec
  GIT_SHALLOW FALSE)
FetchContent_MakeAvailable(ftxui)

# mcap_recorder.cpp：DAQ 事件通道 MCAP 异步录制器
#（本目标内唯一 MCAP_IMPLEMENTATION TU）。
add_executable(xcp_master main.cpp mcap_recorder.cpp)
target_compile_features(xcp_master PRIVATE cxx_std_20)
# mcap::headers：根 CMake FetchContent 引入的 MCAP 纯头库
#（录制格式读写），仅 PRIVATE 链接，不合入 libxcp 主库。
target_link_libraries(xcp_master PRIVATE
  libxcp::libxcp libxcp::a2l
  ftxui::ftxui
  mcap::headers)
# nlohmann/json 以纯头文件 vendor 入库（include/vendor/nlohmann_json），
# 不走 FetchContent；此处只暴露头文件搜索路径（PRIVATE，不外泄给使用方）。
target_include_directories(xcp_master PRIVATE
  ${PROJECT_SOURCE_DIR}/include/vendor/nlohmann_json)
libxcp_configure_program_logging(xcp_master)

if(MSVC)
  target_compile_options(xcp_master PRIVATE /utf-8)
endif()

# libxcp_a2l is the single A2L shared library; keep it beside the tool at runtime.

# 运行期寻址：唯一 A2L 动态库 libxcp_a2l 复制到可执行文件同目录（Windows 无 RPATH）
add_custom_command(TARGET xcp_master POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libxcp::a2l>"
                "$<TARGET_FILE_DIR:xcp_master>")
