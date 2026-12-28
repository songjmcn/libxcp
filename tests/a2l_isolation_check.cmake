# ============================================================================
# a2l_isolation_check.cmake —— A2L 栈隔离自动化（设计 §7.2 T10 / 批次13 T13-18）
#
# 这是 configure 期 P9 扫描的 **ctest 化**版本：门禁必须在"跑测试"时也可复现，
# 而不是只在 cmake 配置时生效（配置缓存复用会跳过 P9）。
#
# 两条大小写敏感扫描（CMake 的 MATCHES 默认大小写敏感）：
#   S1' 桥接层 + adapter 的**公开头**（a2lbridge/include、adapter/include）内
#      `#include <a2l/`（或 "a2l/、`#include <boost/`（或 "boost/）命中数必须 == 0
#      —— 上游 a2llib / Boost 头只能在 SDK 内部源码出现；公开头是唯一 DLL 的
#      可交付接口，消费方不得再看到上游与 Boost 的传递依赖。
#      src/ 内部源码（装载器/映射层）允许包含上游头，不再扫描。
#   S2 主树 include/ 与 src/ 内以下模式命中数必须 == 0 —— 主库 libxcp 不得
#      知道 A2L 栈的存在（对等库方向纪律）：
#        a) 字面量 `liba2l` / `a2lbridge` / `calmcar::xcp::a2l`（全名引用）；
#        b) B4 整改新增：`#include` 公开头路径（`libxcp/a2l/` 桥接公开头、
#           `a2l/a2l_measurement` / `a2l/event_bound` 适配公开头）——核心经
#           公开头反向依赖 A2L 栈的最自然写法，路径不含 a) 的任何字面量；
#        c) B4 整改新增：相对命名空间引用 `a2l::`（覆盖 `using X = a2l::Y`、
#           `a2l::A2lBridge` 等，不必写全 calmcar::xcp::a2l）与
#           `using namespace a2l;`  using 指令。
#
# 用法（由 tests/CMakeLists.txt 的 add_test 调用）：
#   cmake -DA2L_BRIDGE_DIR=<dir> -DA2L_ADAPTER_INCLUDE_DIR=<dir>
#         -DLIBXCP_ROOT_DIR=<dir> -P a2l_isolation_check.cmake
# 命中即非零退出（FATAL_ERROR → cmake -P 返回非 0）。
# ============================================================================

foreach(_var A2L_BRIDGE_DIR A2L_ADAPTER_INCLUDE_DIR LIBXCP_ROOT_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "缺少变量 ${_var}（调用方必须传入）")
    endif()
endforeach()

# --- S1'：公开头禁止直接包含上游 a2llib / Boost 头 -------------------------------
# 唯一 A2L 动态库的公开头（桥接 + adapter）必须自足；src/ 内部源码放行。
file(GLOB_RECURSE _public_files
     LIST_DIRECTORIES false
     "${A2L_BRIDGE_DIR}/include/*" "${A2L_ADAPTER_INCLUDE_DIR}/*")
set(_s1_hits 0)
foreach(_f IN LISTS _public_files)
    file(READ "${_f}" _content)
    # 与 configure 期 P9 同一正则（尖括号与引号两种形式都拦）
    if(_content MATCHES "#include[ \t]*[<\"]a2l/" OR
       _content MATCHES "#include[ \t]*[<\"]boost/")
        message(STATUS "S1 命中：${_f}")
        math(EXPR _s1_hits "${_s1_hits} + 1")
    endif()
endforeach()

# --- S2：主库不得引用 A2L 栈 ----------------------------------------------------
file(GLOB_RECURSE _main_files
     LIST_DIRECTORIES false
     "${LIBXCP_ROOT_DIR}/include/*" "${LIBXCP_ROOT_DIR}/src/*")
set(_s2_hits 0)
set(_s2_files 0)
foreach(_f IN LISTS _main_files)
    file(READ "${_f}" _content)
    math(EXPR _s2_files "${_s2_files} + 1")
    # a) 全名字面量；b) #include 公开头路径（尖括号/引号两式）；
    # c) 相对命名空间引用与 using 指令（B4：核心经公开头 + using 别名
    #    反向依赖 A2L 栈时不写全名，旧三模式检不出）。
    if(_content MATCHES "liba2l" OR _content MATCHES "a2lbridge" OR
       _content MATCHES "calmcar::xcp::a2l" OR
       _content MATCHES "#include[ \t]*[<\"]libxcp/a2l/" OR
       _content MATCHES "#include[ \t]*[<\"]a2l/(a2l_measurement|event_bound)" OR
       _content MATCHES "a2l::" OR
       _content MATCHES "using[ \t]+namespace[ \t]+a2l[ \t]*;")
        message(STATUS "S2 命中：${_f}")
        math(EXPR _s2_hits "${_s2_hits} + 1")
    endif()
endforeach()

if(_public_files STREQUAL "")
    message(FATAL_ERROR "S1 扫描目录为空（A2L_BRIDGE_DIR=${A2L_BRIDGE_DIR} / "
                        "A2L_ADAPTER_INCLUDE_DIR=${A2L_ADAPTER_INCLUDE_DIR} 是否正确？）")
endif()
if(_s2_files EQUAL 0)
    message(FATAL_ERROR "S2 扫描文件数为 0（LIBXCP_ROOT_DIR=${LIBXCP_ROOT_DIR} 是否正确？）")
endif()

if(NOT _s1_hits EQUAL 0)
    message(FATAL_ERROR
            "T10 隔离自动化失败：桥接/adapter 公开头内出现 ${_s1_hits} 处"
            "上游 a2llib 或 Boost 头包含（公开头必须自足）")
endif()
if(NOT _s2_hits EQUAL 0)
    message(FATAL_ERROR
            "T10 隔离自动化失败：主树 include/ 或 src/ 内出现 ${_s2_hits} 处"
            " A2L 栈引用（libxcp 必须与 A2L 栈无耦合）")
endif()
list(LENGTH _public_files _public_count)
message(STATUS "T10 隔离自动化通过：S1' 扫描 ${_public_count} 个公开头、"
               "S2 扫描 ${_s2_files} 个主树文件，命中均为 0")
