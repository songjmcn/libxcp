# ============================================================================
# a2l_export_surface_check.cmake —— A2L 唯一动态库导出面门禁（WP4）
#
# 逐平台读取 libxcp_a2l 的导出表：
#   Windows : dumpbin /EXPORTS
#   macOS   : nm -gU
#   Linux   : nm -D --defined-only
#
# 断言（命中即 FATAL_ERROR → ctest 失败）：
#   1. 导出表非空，且每个符号都属于公开头里 LIBXCP_A2L_API 标注的接口
#      （A2lBridge 成员、桥接/适配公开自由函数、两个适配数据库类及其 typeinfo/
#      vtable），不允许出现"未标注却外露"的符号；
#   2. 不得泄漏 boost / uchardet / a2l Flex/上游解析器 / 旧 liba2l DTO 符号；
#   3. 不得导出核心库符号（calmcar::xcp 核心的 MeasurementSession、XcpMaster 等
#      —— 适配层只 PRIVATE 引用核心公开头，不产生核心符号依赖）。
#
# 用法（由 tests/CMakeLists.txt 的 add_test 调用）：
#   cmake -DA2L_SHARED_LIB=<path> -DA2L_PLATFORM=APPLE|LINUX|WINDOWS
#         [-DA2L_NM=<nm>] [-DA2L_DUMPBIN=<dumpbin>] -P a2l_export_surface_check.cmake
# ============================================================================

foreach(_var A2L_SHARED_LIB A2L_PLATFORM)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "缺少变量 ${_var}（调用方必须传入）")
    endif()
endforeach()

if(NOT EXISTS "${A2L_SHARED_LIB}")
    message(FATAL_ERROR "找不到 A2L 动态库：${A2L_SHARED_LIB}")
endif()

set(_raw "")

if(A2L_PLATFORM STREQUAL "APPLE")
    # macOS：-g 只列外部符号，-U 不列未定义的导入符号。
    if(NOT DEFINED A2L_NM OR A2L_NM STREQUAL "")
        message(FATAL_ERROR "APPLE 平台必须传入 A2L_NM")
    endif()
    execute_process(COMMAND "${A2L_NM}" -gU "${A2L_SHARED_LIB}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _raw ERROR_VARIABLE _err)
elseif(A2L_PLATFORM STREQUAL "LINUX")
    if(NOT DEFINED A2L_NM OR A2L_NM STREQUAL "")
        message(FATAL_ERROR "LINUX 平台必须传入 A2L_NM")
    endif()
    execute_process(COMMAND "${A2L_NM}" -D --defined-only "${A2L_SHARED_LIB}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _raw ERROR_VARIABLE _err)
elseif(A2L_PLATFORM STREQUAL "WINDOWS")
    if(NOT DEFINED A2L_DUMPBIN OR A2L_DUMPBIN STREQUAL "" OR
       NOT EXISTS "${A2L_DUMPBIN}")
        message(FATAL_ERROR "WINDOWS 平台必须传入存在的 A2L_DUMPBIN")
    endif()
    execute_process(COMMAND "${A2L_DUMPBIN}" /EXPORTS "${A2L_SHARED_LIB}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _raw ERROR_VARIABLE _err)
else()
    message(FATAL_ERROR "未知 A2L_PLATFORM=${A2L_PLATFORM}（只接受 APPLE/LINUX/WINDOWS）")
endif()

if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "读取导出表失败（rc=${_rc}）：${_err}")
endif()

# --- 解析导出符号名 ---------------------------------------------------------
string(REPLACE "\r" "" _text "${_raw}")
string(REPLACE "\n" ";" _lines "${_text}")
set(_exports "")

foreach(_line IN LISTS _lines)
    if(A2L_PLATFORM STREQUAL "WINDOWS")
        # "  123    4 00012345 ?Foo@@..." 或 "  123    4 00012345 Foo (forwarded ...)"
        if(_line MATCHES "^[ \t]*[0-9]+[ \t]+[0-9A-Fa-f]+[ \t]+[0-9A-Fa-f]+[ \t]+([^ \t].*)$")
            set(_name "${CMAKE_MATCH_1}")
            # 去掉 dumpbin 的 "(forwarded to ...)" 尾注
            string(REGEX REPLACE "[ \t]+\\(.*$" "" _name "${_name}")
            list(APPEND _exports "${_name}")
        endif()
    else()
        # "0000000000001234 T _ZN..."（macOS 的 nm 符号带前导下划线）
        if(_line MATCHES "^[0-9A-Fa-f]+ [A-Za-z] (.*)$")
            set(_name "${CMAKE_MATCH_1}")
            # macOS：去掉 c++ 符号的前导下划线；Linux：去掉 @VERSION 后缀。
            string(REGEX REPLACE "^_+" "" _name "${_name}")
            string(REGEX REPLACE "@.*$" "" _name "${_name}")
            list(APPEND _exports "${_name}")
        endif()
    endif()
endforeach()

list(LENGTH _exports _export_count)
if(_export_count EQUAL 0)
    message(FATAL_ERROR "导出表为空（工具输出格式不符或库未导出任何符号）")
endif()

# --- 1) 白名单：只允许 LIBXCP_A2L_API 标注的公开接口 --------------------------
# 这些名字在 Itanium 与 MSVC 修饰名中都会原样出现，所以可直接按子串匹配。
set(_allowed_tokens
    A2lBridge
    A2lMeasurementDatabase
    EventBoundMeasurementDatabase
    EvaluateToPhysical
    EvaluateFromPhysical
    ConvertForward
    ConvertInverse
    CheckRecordLayoutExecutable
    ComputeElementAddress
    CountElements
    ToString)

# --- 2) 黑名单：Boost / uchardet / 上游解析器 / 旧 DTO 符号绝不允许外露 ------
set(_forbidden_patterns
    "boost"
    "uchardet"
    "a2lFlexLexer"
    "liba2l"
    "SymbolSnapshot"
    "Dto"
    "A2lFile"
    "A2lProject"
    "A2lMemorySegment"
    "XcpDataBlock"
    "MeasurementSession"
    "MeasurementPlanner"
    "XcpMaster")

set(_bad_unknown "")
set(_bad_forbidden "")

foreach(_name IN LISTS _exports)
    set(_allowed FALSE)
    foreach(_tok IN LISTS _allowed_tokens)
        string(FIND "${_name}" "${_tok}" _pos)
        if(NOT _pos EQUAL -1)
            set(_allowed TRUE)
            break()
        endif()
    endforeach()
    if(NOT _allowed)
        list(APPEND _bad_unknown "${_name}")
    endif()

    foreach(_pat IN LISTS _forbidden_patterns)
        string(FIND "${_name}" "${_pat}" _pos)
        if(NOT _pos EQUAL -1)
            list(APPEND _bad_forbidden "${_pat} :: ${_name}")
            break()
        endif()
    endforeach()
endforeach()

if(NOT _bad_unknown STREQUAL "")
    list(LENGTH _bad_unknown _n)
    list(SUBLIST _bad_unknown 0 20 _shown)
    message(FATAL_ERROR
        "导出面门禁失败：发现 ${_n} 个未标注却外露的符号：\n${_shown}\n"
        "（只有公开头中 LIBXCP_A2L_API 标注的接口才能进入导出面）")
endif()

if(NOT _bad_forbidden STREQUAL "")
    list(LENGTH _bad_forbidden _n)
    list(SUBLIST _bad_forbidden 0 20 _shown)
    message(FATAL_ERROR
        "导出面门禁失败：发现 ${_n} 个禁止泄漏的符号（Boost/上游/DTO/核心）：\n${_shown}")
endif()

message(STATUS
    "A2L 导出面门禁通过：${_export_count} 个导出符号全部属于公开 API，"
    "无 Boost/上游/DTO 泄漏，无核心库符号")
