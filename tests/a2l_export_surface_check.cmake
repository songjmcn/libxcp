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
#      vtable），不允许出现"未标注却外露"的符号；白名单按修饰名锚定精确匹配
#      （B3 整改：子串匹配会放行名字含白名单词的内部符号，如
#      detail::ConvertForwardHelper），Itanium 与 MSVC 两套锚定分别见下文；
#   2. 不得泄漏 boost / uchardet / a2l Flex/上游解析器 / 旧 liba2l DTO 符号；
#   3. 不得导出核心库符号（calmcar::xcp 核心的 MeasurementSession、XcpMaster 等
#      —— 适配层只 PRIVATE 引用核心公开头，不产生核心符号依赖）。
# B12 取证增强：任何失败额外打印原始符号表摘录（前 40 行），只作失败
# 诊断输出，不参与白名单/黑名单判定（APPLE/LINUX/WINDOWS 三分支共用）。
#
# 用法（由 tests/CMakeLists.txt 的 add_test 调用）：
#   cmake -DA2L_SHARED_LIB=<path> -DA2L_PLATFORM=APPLE|LINUX|WINDOWS
#         [-DA2L_NM=<nm>] [-DA2L_DUMPBIN=<dumpbin>] -P a2l_export_surface_check.cmake
# ============================================================================

cmake_policy(SET CMP0054 NEW)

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
    message(FATAL_ERROR "读取导出表失败（rc=${_rc}）：${_err}\n原始工具输出：\n${_raw}")
endif()

# --- 解析导出符号名 ---------------------------------------------------------
string(REPLACE "\r" "" _text "${_raw}")
string(REPLACE "\n" ";" _lines "${_text}")
# B12 取证增强：失败诊断用的原始符号表摘录（前 40 行）。只在 FATAL_ERROR
# 时打印现场（供 CI artifact 取证），不参与任何白名单/黑名单判定；
# APPLE/LINUX/WINDOWS 三个平台分支的失败路径共用该诊断。
list(SUBLIST _lines 0 40 _raw_excerpt_lines)
string(REPLACE ";" "\n" _raw_excerpt "${_raw_excerpt_lines}")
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
    message(FATAL_ERROR "导出表为空（工具输出格式不符或库未导出任何符号）\n"
        "原始符号表摘录（前 40 行）：\n${_raw_excerpt}")
endif()

# --- 1) 白名单：只允许 LIBXCP_A2L_API 标注的公开接口 --------------------------
# B3 整改：由"名字子串包含"改为"修饰名锚定精确匹配"。公开头共 13 处
# LIBXCP_A2L_API 标注（3 个类级 + 10 个自由函数，ToString 有 3 个重载），
# 白名单与之逐一对应，并与 thirdparty/a2l-sdk/CMakeLists.txt 的 Linux
# version script 同步收紧。两套锚定方案：
#   Itanium（macOS/Linux）：命名空间前缀 + 长度前缀精确名。长度前缀
#     （如 9A2lBridge、14ConvertForward）是修饰名的组成部分，天然排除
#     A2lBridgeHelper、ConvertForwardHelper 这类更长的同前缀名字；
#     自由函数名后紧跟 E（嵌套名结束、参数列表开始）；GCC 对返回类型含
#     std::string 的函数会插入 cxx11 ABI tag B5cxx11（如 ConvertForward/
#     EvaluateToPhysical 返回 Result<PhysicalValue>），故允许 (B5cxx11)?E。
#     类成员后跟成员名（前缀匹配天然兼容成员上的 ABI tag）。
#     类级标注 ⇒ 该类全部成员（含构造/析构/const 成员）属公开 API；
#     两个适配类另允许 typeinfo(ZTI)/typeinfo 名(ZTS)/vtable(ZTV) 精确符号。
#   MSVC（Windows）：?名字@类@命名空间…@@ 锚定。命名空间后缀
#     @a2l@xcp@calmcar@@（桥接）/ @xcp@calmcar@@（适配）精确，类名以 @
#     定界；??0/??1 构造/析构、??_G/??_E 删除析构、??_7 vtable、
#     ??_R0..R4 RTTI 均按完整类名锚定（类名前必须是 ?AV 或 @，排除
#     FooA2lMeasurementDatabase 这类同后缀内部类）。
if(A2L_PLATFORM STREQUAL "WINDOWS")
    set(_allowed_patterns
        # A2lBridge（calmcar::xcp::a2l，类级标注）：普通成员 + 构造/析构/删除析构
        "^\\?[^?@]+@A2lBridge@a2l@xcp@calmcar@@"
        "^\\?\\?(_[FGE]|[01])A2lBridge@a2l@xcp@calmcar@@"
        # 8 个自由函数（calmcar::xcp::a2l；ToString 的 3 个重载共用同名前缀）
        "^\\?(EvaluateToPhysical|EvaluateFromPhysical|ConvertForward|ConvertInverse|CheckRecordLayoutExecutable|ComputeElementAddress|CountElements|ToString)@a2l@xcp@calmcar@@"
        # 两个适配数据库类（calmcar::xcp，类级标注）：成员 + 构造/析构/删除析构
        "^\\?[^?@]+@A2lMeasurementDatabase@xcp@calmcar@@"
        "^\\?\\?(_[FGE]|[01])A2lMeasurementDatabase@xcp@calmcar@@"
        "^\\?[^?@]+@EventBoundMeasurementDatabase@xcp@calmcar@@"
        "^\\?\\?(_[FGE]|[01])EventBoundMeasurementDatabase@xcp@calmcar@@"
        # 适配类 vtable（??_7…6B@）与 RTTI（??_R0 类型描述符、??_R1 基类描述符、
        # ??_R2 基类数组、??_R3 类层次描述符、??_R4 完整对象定位符）
        "^\\?\\?_7A2lMeasurementDatabase@xcp@calmcar@@6B@"
        "^\\?\\?_7EventBoundMeasurementDatabase@xcp@calmcar@@6B@"
        "^\\?\\?_R[0-4](\\?AV|.*@)?A2lMeasurementDatabase@xcp@calmcar@@"
        "^\\?\\?_R[0-4](\\?AV|.*@)?EventBoundMeasurementDatabase@xcp@calmcar@@")
else()
    set(_allowed_patterns
        # A2lBridge 成员（非 const ZN / const ZNK；含构造 C1/C2、析构 D1/D2）
        "^ZN7calmcar3xcp3a2l9A2lBridge"
        "^ZNK7calmcar3xcp3a2l9A2lBridge"
        # 8 个自由函数：长度前缀精确名 + E（嵌套名结束）
        "^ZN7calmcar3xcp3a2l18EvaluateToPhysical(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l20EvaluateFromPhysical(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l14ConvertForward(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l14ConvertInverse(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l27CheckRecordLayoutExecutable(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l21ComputeElementAddress(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l13CountElements(B5cxx11)?E"
        "^ZN7calmcar3xcp3a2l8ToString(B5cxx11)?E"
        # 两个适配数据库类成员（calmcar::xcp 命名空间，非 const ZN / const ZNK）
        "^ZN7calmcar3xcp22A2lMeasurementDatabase"
        "^ZNK7calmcar3xcp22A2lMeasurementDatabase"
        "^ZN7calmcar3xcp29EventBoundMeasurementDatabase"
        "^ZNK7calmcar3xcp29EventBoundMeasurementDatabase"
        # 适配类 typeinfo(ZTI)/typeinfo 名(ZTS)/vtable(ZTV)：尾随 E 精确收尾
        "^ZT[IVS]N7calmcar3xcp22A2lMeasurementDatabaseE$"
        "^ZT[IVS]N7calmcar3xcp29EventBoundMeasurementDatabaseE$")
endif()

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
    # 锚定精确匹配：任一白名单正则完整命中才放行（子串包含不再有效）
    foreach(_pat IN LISTS _allowed_patterns)
        if(_name MATCHES "${_pat}")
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
        "（只有公开头中 LIBXCP_A2L_API 标注的接口才能进入导出面）\n"
        "原始符号表摘录（前 40 行）：\n${_raw_excerpt}")
endif()

if(NOT _bad_forbidden STREQUAL "")
    list(LENGTH _bad_forbidden _n)
    list(SUBLIST _bad_forbidden 0 20 _shown)
    message(FATAL_ERROR
        "导出面门禁失败：发现 ${_n} 个禁止泄漏的符号（Boost/上游/DTO/核心）：\n${_shown}\n"
        "原始符号表摘录（前 40 行）：\n${_raw_excerpt}")
endif()

message(STATUS
    "A2L 导出面门禁通过：${_export_count} 个导出符号全部属于公开 API，"
    "无 Boost/上游/DTO 泄漏，无核心库符号")
