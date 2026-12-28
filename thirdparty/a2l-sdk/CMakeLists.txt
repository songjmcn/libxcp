# =============================================================================
# liba2l_sdk —— A2L 栈唯一构建工程（设计文档 §5.3 / R4.3 + 批次9 工程合并）
#
# 一个工程一次构建，产出主树消费的全部产物：
#   libxcp_a2l.dll / libxcp_a2l.lib      —— A2L 场景唯一动态库：桥接层 + 适配层 +
#                                           上游 a2l 与全部 Boost 静态库整体吞入
#   include/libxcp + include/a2l          —— 公开头（桥接层 + 适配层）
#   uchardet 桩                           —— 上游硬依赖的最小可链接面（子工程）
#
# 依赖解析策略（禁止写死绝对路径）：
#   Boost    : 两种消费形态——主树 add_subdirectory（默认形态，A2L 栈为必编
#              组件）时由根 CMakeLists.txt 先行 find_package(Boost CONFIG)
#              （自动发现 + FATAL_ERROR 指引）；独立构建（build-sdk.ps1，可选
#              SDK 开发入口）时由脚本传入 -DBoost_DIR=<...>/cmake/Boost-<ver>
#   uchardet : 本工程自有子工程（预置 uchardet_FOUND + ALIAS 目标使上游跳过
#              find_package；旧"假包文件对 + CMAKE_PREFIX_PATH"机制批次9退役）
#
# 上游 thirdparty/a2llib 为 git 子模块，本工程只 add_subdirectory 消费，
# 绝不修改其任何文件；通过缓存级 option 关闭 TOOLS/TEST/DOC/FLEX，并由本 SDK
# 在目标级处理跨平台构建差异（日志实现替换、标准头兼容），不写入子模块。
# =============================================================================

# 最低版本 3.20：与 thirdparty/a2llib 上游声明一致；本工程未使用 3.21+ 的新命令，
# 降到这里才能直接使用 Ubuntu 22.04 自带的 CMake 3.22。
cmake_minimum_required(VERSION 3.20)

project(liba2l_sdk
        VERSION 0.1.0
        DESCRIPTION "Shared library wrapper around a2llib (MIT)"
        LANGUAGES CXX)

# --- 全局编译约束 -------------------------------------------------------------
set(CMAKE_CXX_STANDARD 23)          # 上游要求 C++23（§5.1）
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/utf-8 /W4)
endif ()

# --- uchardet 桩（本工程子项目；方案 A / A-8，§5.2）---------------------------
# 上游 script/uchardet.cmake:6 以 if(NOT uchardet_FOUND) 守卫
# find_package(uchardet CONFIG REQUIRED)：先 add_subdirectory 桩库，再预置
# uchardet_FOUND（普通变量，子作用域可见）即跳过查找；接口目标名
# uchardet::libuchardet 正是上游 a2l 目标 PUBLIC 链接（CMakeLists.txt:369）的名字。
add_subdirectory(uchardet-shim ${CMAKE_CURRENT_BINARY_DIR}/uchardet-shim-build)
set(uchardet_FOUND TRUE)

# --- 上游 a2llib（子模块）-----------------------------------------------------
# 强制缓存值：避免其 FetchContent(expat/googletest/doxygen/flex) 分支被激活
set(A2L_TOOLS OFF CACHE BOOL "" FORCE)
set(A2L_TEST OFF CACHE BOOL "" FORCE)
set(A2L_DOC OFF CACHE BOOL "" FORCE)
set(A2L_FLEX OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../a2llib
                 ${CMAKE_CURRENT_BINARY_DIR}/a2llib-build)

# 上游 a2l 的静态对象最终整体并入唯一 A2L 动态库：把其默认符号可见性
# 收窄为 hidden（不修改子模块源码/构建文件，只在父工程设置目标属性），
# 只有桥接/适配公开头上 LIBXCP_A2L_API 标注的接口才进入导出面。
set_target_properties(a2l PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

# --- 用 Boost.Locale 替换上游日志的 chrono tzdb 实现 -----------------------------
# 部分 libc++ 尚未实现 std::chrono::current_zone/time_zone。只调整 a2l target
# 的 source 列表，不改 git 子模块文件；保留日志类的其余接口和行为。
get_target_property(_a2l_source_files a2l SOURCES)
list(LENGTH _a2l_source_files _a2l_source_count_before)
list(FILTER _a2l_source_files EXCLUDE REGEX "(^|/)src/a2llogstream\\.cpp$")
list(LENGTH _a2l_source_files _a2l_source_count_after)
if (_a2l_source_count_before EQUAL _a2l_source_count_after)
    message(FATAL_ERROR "Unable to replace a2llib src/a2llogstream.cpp")
endif ()
set_property(TARGET a2l PROPERTY SOURCES "${_a2l_source_files}")
target_sources(a2l PRIVATE src/a2llogstream_boost_locale.cpp)

# 上游源文件有未显式包含的标准头：amlsection.cpp 使用 ranges::find_if，
# a2ltask.cpp 使用 std::ostringstream。通过 PCH 提供直接依赖，避免依赖传递包含。
target_precompile_headers(a2l PRIVATE <algorithm> <sstream>)

# --- Boost 库目录注入链接搜索路径 ---------------------------------------------
# a2l.lib 内嵌 /DEFAULTLIB:libboost_locale-vc143-mt-x64-1_86.lib 引用（裸文件名，
# 由上游把 Boost 头文件中的 autolink 指令一并编入静态库）。VS 生成器不会自动提供
# Boost 的库目录作为 AdditionalLibraryDirectories，导致 LNK1104。这里从已解析的
# Boost 库目录补进 liba2l 的链接搜索路径。
# Boost 来源（两种消费形态）：
#   - 主树 add_subdirectory：根 CMakeLists.txt 在挂载前 find_package(Boost CONFIG)
#     （自动发现 + FATAL_ERROR 指引），本工程直接复用其缓存结果；
#   - build-sdk.ps1 独立构建：脚本传入 -DBoost_DIR=<...>/cmake/Boost-<ver>。
# 两条路径最终都落到同一次 find_package（CONFIG 包幂等）。
# B8 整改：版本区间 [1.86.0, 1.87.0)。依据：三平台 CI（linux.yml/macos.yml/
# msbuild.yml 的 BOOST_VERSION）、本机 macOS、Linux 验证容器与 Windows VM
# 全部固定 Boost 1.86.0；项目口径即三平台统一 1.86.0（见 macos.yml 注释：
# brew 漂移版本的 locale/filesystem ABI 差异只在运行时暴露）。下限取已验证
# 版本，上限排除未验证的漂移版本；与根 CMakeLists.txt 的区间保持一致。
find_package(Boost 1.86.0...<1.87.0 CONFIG REQUIRED COMPONENTS locale filesystem process)
# B8 补充：Boost 官方 BoostConfigVersion.cmake 不处理版本区间（只判不低于
# 下限），区间上限对其不生效，显式复核上限（与根 CMakeLists.txt 同口径）。
if(Boost_VERSION VERSION_GREATER_EQUAL 1.87.0)
    message(FATAL_ERROR
            "a2l-sdk requires Boost 1.86.x, but found ${Boost_VERSION} at "
            "${Boost_DIR}. Pass -DBoost_DIR=<prefix>/lib/cmake/Boost-1.86.0.")
endif()
if (TARGET Boost::locale)
    get_target_property(_liba2l_boost_loc Boost::locale IMPORTED_LOCATION_RELEASE)
    if (NOT _liba2l_boost_loc)
        get_target_property(_liba2l_boost_loc Boost::locale IMPORTED_IMPLIB_RELEASE)
    endif ()
endif ()
if (_liba2l_boost_loc)
    get_filename_component(_liba2l_boost_libdir "${_liba2l_boost_loc}" DIRECTORY)
else ()
    # 兜底：Boost_DIR = <prefix>/lib/cmake/Boost-<ver> → <prefix>/lib
    get_filename_component(_liba2l_boost_libdir "${Boost_DIR}/../../" ABSOLUTE)
endif ()
message(STATUS "liba2l: Boost 库搜索目录 = ${_liba2l_boost_libdir}")

# --- 桥接层（对象库；随后与适配层 + 上游 a2l 合成唯一 A2L 动态库）-----------
# bridge 的公开头不引用主树 libxcp 头；其实现（a2l_loader.hpp 等）直接使用上游
# a2llib 头（不再有跨 DLL 的 DTO 边界）。C++20 约束在子工程目标级自带。
add_subdirectory(a2lbridge ${CMAKE_CURRENT_BINARY_DIR}/a2lbridge-build)

if(TARGET libxcp)
    # --- 适配层（对象库；只在主树构建时可用，依赖核心公开头）------------------
    add_subdirectory(adapter ${CMAKE_CURRENT_BINARY_DIR}/adapter-build)

    # --- libxcp_a2l：A2L 场景唯一动态库 ---------------------------------------
    # 桥接层 + 适配层 + 上游 a2l 静态库（经 PRIVATE 链接）合成一个 SHARED 目标；
    # 下游只链接 libxcp::a2l 并包含公开头，不再有中间 liba2l.dll 与 ABI 版本税。
    add_library(libxcp_a2l SHARED
        $<TARGET_OBJECTS:libxcp_a2lbridge>
        $<TARGET_OBJECTS:libxcp_measurement_adapter>)
    add_library(libxcp::a2l ALIAS libxcp_a2l)

    # OBJECT 库不传播 usage requirements：此处自建 PUBLIC 接口（头路径 + C++20）。
    # B5 整改：核心头路径由 CMAKE_SOURCE_DIR（超级工程 add_subdirectory 集成时
    # 指向外部根，下游找不到核心头）改为相对本工程目录锚定：
    # thirdparty/a2l-sdk 上溯两级即 libxcp 根，独立构建与超级工程两种形态一致。
    target_compile_features(libxcp_a2l PUBLIC cxx_std_20)
    target_include_directories(libxcp_a2l
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/a2lbridge/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/adapter/include>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

    set_target_properties(libxcp_a2l PROPERTIES
        OUTPUT_NAME xcp_a2l
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)

    # Windows 导出宏方向：只在库内（对象库编译）定义 BUILDING_DLL。
    target_compile_definitions(libxcp_a2l PRIVATE LIBXCP_A2L_BUILDING_DLL)
    target_compile_definitions(libxcp_a2lbridge PRIVATE LIBXCP_A2L_BUILDING_DLL)
    target_compile_definitions(libxcp_measurement_adapter PRIVATE LIBXCP_A2L_BUILDING_DLL)

    # 上游 a2l 静态库与其 Boost 运行依赖整体吞入本 DLL；依赖仅用于实现，
    # 不向消费者传播（PRIVATE）。a2l 的 PUBLIC 头路径经此编译期可用。
    target_link_libraries(libxcp_a2l PRIVATE
        libxcp_a2lbridge libxcp_measurement_adapter a2l
        Boost::locale Boost::filesystem Boost::process)

    # 把 Boost 库目录加入链接搜索路径（MSVC 的 autolink 裸库名需要 /LIBPATH）
    target_link_directories(libxcp_a2l PRIVATE "${_liba2l_boost_libdir}")

    # --- 导出面收口：静态吞入的 Boost / uchardet 符号不得泄漏 -------------------
    # 这些静态库不是本工程目标，无法施加 hidden 可见性；在这里用链接器层面的
    # 隐藏清单把它们挡在导出面之外（Windows 无 dllexport 默认不外露，无需处理）。
    if(APPLE)
        set(_a2l_hidden_symbols "${CMAKE_CURRENT_BINARY_DIR}/libxcp_a2l_unexported.txt")
        file(WRITE "${_a2l_hidden_symbols}" "*boost*\n*uchardet*\n")
        target_link_options(libxcp_a2l PRIVATE
            "-Wl,-unexported_symbols_list,${_a2l_hidden_symbols}")
    elseif(UNIX)
        # GNU ld / lld：--exclude-libs ALL 把来自静态库的符号改为 local。
        target_link_options(libxcp_a2l PRIVATE "-Wl,--exclude-libs,ALL")
        # --exclude-libs 只管静态库成员；OBJECT 库自身目标文件里 libstdc++ 头文件的
        # 模板实例带 _GLIBCXX_VISIBILITY(default)，-fvisibility=hidden 也压不住，
        # 会在 Linux 导出面上外露。这里用 version script 把白名单之外的符号置
        # local；白名单与 tests/a2l_export_surface_check.cmake 的 _allowed_patterns
        # 同步（B3 整改：锚定精确匹配，只有 LIBXCP_A2L_API 标注的公开接口可导出）。
        # Itanium 修饰名锚定：命名空间前缀 + 长度前缀精确名（长度前缀天然排除
        # ConvertForwardHelper 这类更长的同前缀内部名）；类成员 glob 以类名
        # 收尾后通配，RTTI 符号以尾随 E 精确收尾。
        # 返工（Lead 裁定）：Linux ELF 原始符号带 Itanium _Z 前缀（_ZN…），
        # version script 按整名 glob 匹配，故每条 pattern 必须带前导 _；
        # 门禁脚本侧已统一剥前导下划线，白名单正则不受影响。
        # 返工2（容器实测）：GCC 对返回类型含 std::string 的自由函数插入
        # cxx11 ABI tag（ConvertForwardB5cxx11E…），故自由函数 glob 不锚定
        # 尾随 E，只靠长度前缀锚定精确名（自由函数名后不可能再嵌套名字组件，
        # 20ConvertForwardHelper 这类更长内部名长度前缀不同，仍被排除）。
        set(_a2l_export_map "${CMAKE_CURRENT_BINARY_DIR}/libxcp_a2l_exports.map")
        file(WRITE "${_a2l_export_map}"
"{
  global:
    _ZN7calmcar3xcp3a2l9A2lBridge*;
    _ZNK7calmcar3xcp3a2l9A2lBridge*;
    _ZN7calmcar3xcp3a2l18EvaluateToPhysical*;
    _ZN7calmcar3xcp3a2l20EvaluateFromPhysical*;
    _ZN7calmcar3xcp3a2l14ConvertForward*;
    _ZN7calmcar3xcp3a2l14ConvertInverse*;
    _ZN7calmcar3xcp3a2l27CheckRecordLayoutExecutable*;
    _ZN7calmcar3xcp3a2l21ComputeElementAddress*;
    _ZN7calmcar3xcp3a2l13CountElements*;
    _ZN7calmcar3xcp3a2l8ToString*;
    _ZN7calmcar3xcp22A2lMeasurementDatabase*;
    _ZNK7calmcar3xcp22A2lMeasurementDatabase*;
    _ZN7calmcar3xcp29EventBoundMeasurementDatabase*;
    _ZNK7calmcar3xcp29EventBoundMeasurementDatabase*;
    _ZTIN7calmcar3xcp22A2lMeasurementDatabaseE;
    _ZTSN7calmcar3xcp22A2lMeasurementDatabaseE;
    _ZTVN7calmcar3xcp22A2lMeasurementDatabaseE;
    _ZTIN7calmcar3xcp29EventBoundMeasurementDatabaseE;
    _ZTSN7calmcar3xcp29EventBoundMeasurementDatabaseE;
    _ZTVN7calmcar3xcp29EventBoundMeasurementDatabaseE;
  local: *;
};
")
        target_link_options(libxcp_a2l PRIVATE
            "-Wl,--version-script=${_a2l_export_map}")
        # map 由 file(WRITE) 在 configure 期生成，链接器不会自动追踪它；
        # 显式登记为链接依赖，白名单变更后增量构建才会重新链接生效
        # （返工2 容器实测：缺此依赖时 ninja "no work to do"，旧导出面残留）。
        set_target_properties(libxcp_a2l PROPERTIES LINK_DEPENDS "${_a2l_export_map}")
    endif()
endif()
