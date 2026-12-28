# =============================================================================
# xcp_slave_demo —— 独立 XCPlite UDP Slave 与显式 A2L 生成示例
#
# 该目标仅在 LIBXCP_BUILD_EXAMPLES=ON 时构建；A2L AML 源路径经 CMake 注入，
# 不向代码写入开发机绝对路径，也不修改 thirdparty/XCPlite。
# =============================================================================

set(XCPLITE_A2L_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/thirdparty/XCPlite")

add_executable(xcp_slave_demo
        main.cpp
        slave_model.cpp
        slave_registry.cpp)
target_compile_features(xcp_slave_demo PRIVATE cxx_std_20)
target_link_libraries(xcp_slave_demo PRIVATE
        xcplite::xcplite
        libxcp::a2l)
libxcp_configure_program_logging(xcp_slave_demo)
target_compile_definitions(xcp_slave_demo PRIVATE
        XCP_104_AML_FILE="${XCPLITE_A2L_INCLUDE_DIR}/XCP_104.aml"
        XCP_THIRDPARTY_DIR="${PROJECT_SOURCE_DIR}/thirdparty")
if(WIN32)
  target_link_libraries(xcp_slave_demo PRIVATE ws2_32)
endif()
if(MSVC)
  target_compile_options(xcp_slave_demo PRIVATE /utf-8)
endif()

# A2L 桥接库可能依赖运行期 liba2l 动态库，复制到示例可执行文件目录。

# tests 子目录先于 examples 配置：测试源码和 TARGET_FILE genex 已在
# tests/CMakeLists.txt 注册，此处在目标存在后补全构建依赖。
if(TARGET XcpliteIntegration)
  add_dependencies(XcpliteIntegration xcp_slave_demo)
endif()

# 本示例自有日志布点的黑盒验证：tests 目录先于 examples 配置，因此
# 依赖 xcp_slave_demo 目标的测试必须在此处注册。
if(LIBXCP_ENABLE_LOG AND LIBXCP_BUILD_TESTS)
  add_test(NAME LibxcpLogSlaveDemoA2l
           COMMAND ${CMAKE_COMMAND}
                   "-DMODE=slave-a2l"
                   "-DPROGRAM_EXE=$<TARGET_FILE:xcp_slave_demo>"
                   "-DTEST_ROOT=${PROJECT_BINARY_DIR}/tests/log-behavior"
                   -P "${PROJECT_SOURCE_DIR}/tests/logging_behavior_test.cmake")
endif()

# B2/B3 端到端接线测试：复用 xcp_slave_demo 双实例 + pty 驱动 xcp_master。
# 仅在 UNIX（需要 pty）且同时构建工具与测试时注册；pty 不可用的环境由脚本
# 以退出码 77 跳过（SKIP_RETURN_CODE），不做假通过。Windows 无 pty，不注册。
# 该测试在 ThreadSanitizer 构建下同时承担 B1（标定视图跨线程刷新）回归。
if(LIBXCP_BUILD_TESTS AND LIBXCP_BUILD_TOOLS AND UNIX AND TARGET xcp_master)
  find_program(LIBXCP_WIRING_PYTHON NAMES python3 python)
  if(LIBXCP_WIRING_PYTHON)
    add_test(NAME XcpMasterWiring
             COMMAND "${LIBXCP_WIRING_PYTHON}" -u
                     "${PROJECT_SOURCE_DIR}/tests/xcp_master_wiring_test.py"
                     "--tool" "$<TARGET_FILE:xcp_master>"
                     "--slave" "$<TARGET_FILE:xcp_slave_demo>")
    # -u 配合脚本内的 flush，确保超时被杀前每个 PASS/FAIL 已进入 CTest 日志；
    # 否则 Python 管道缓冲会把「第一个失败标记」一起吞掉。
    set_tests_properties(XcpMasterWiring PROPERTIES
             SKIP_RETURN_CODE 77
             RUN_SERIAL TRUE
             TIMEOUT 240
             LABELS "integration;wiring")
  endif()
endif()

# 运行期寻址：唯一 A2L 动态库 libxcp_a2l 复制到可执行文件同目录（Windows 无 RPATH）
add_custom_command(TARGET xcp_slave_demo POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libxcp::a2l>"
                "$<TARGET_FILE_DIR:xcp_slave_demo>")
