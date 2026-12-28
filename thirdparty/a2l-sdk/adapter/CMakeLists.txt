# =============================================================================
# adapter —— A2L 适配层对象库（并入唯一 A2L 动态库 libxcp_a2l）
#
# 核心 <-> 桥接层之间的唯一接触点：把 a2lbridge 的 A2L 数据库适配成核心的
# IMeasurementDatabase 窄接口；事件绑定适配器（EventBoundMeasurementDatabase）
# 也在此。依赖方向（单向，不可反转）：本库 → libxcp 公开头 + libxcp::a2lbridge。
# 本目标只在主树构建时存在：父工程 thirdparty/a2l-sdk/CMakeLists.txt 以
# if(TARGET libxcp) 守卫本目录。
#
# 不链接核心库：只 PRIVATE 引入核心公开头（不产生核心符号依赖，保证 libxcp_a2l
# 的导出面零核心符号）。对象文件由 libxcp_a2l SHARED 吞入。
# 标准：目标级 C++20 覆盖父工程（上游 a2llib）的 C++23 目录默认值。
# =============================================================================

add_library(libxcp_measurement_adapter OBJECT
    src/a2l_measurement_database.cpp
    src/event_bound_measurement_database.cpp
)

target_compile_features(libxcp_measurement_adapter PRIVATE cxx_std_20)
set_target_properties(libxcp_measurement_adapter PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# include/ 为适配层的公开头根，消费方沿用 "a2l/xxx.hpp" 的既有写法。
target_include_directories(libxcp_measurement_adapter
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        # B5 整改（Lead 批准扩展）：核心头路径由 CMAKE_SOURCE_DIR（超级工程
        # 集成时指向外部根）改为相对本目录锚定；adapter 位于
        # thirdparty/a2l-sdk/adapter，上溯三级即 libxcp 根。
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../include
        ${CMAKE_CURRENT_SOURCE_DIR}/../a2lbridge/include
)

# 仅 PRIVATE 引入桥接层公开头（编译期），不链接任何核心库。
target_link_libraries(libxcp_measurement_adapter PRIVATE libxcp_a2lbridge)

# Windows 下公开头的导出宏方向：本库内编译对象时即 dllexport。
target_compile_definitions(libxcp_measurement_adapter PRIVATE LIBXCP_A2L_BUILDING_DLL)

if(MSVC)
    target_compile_options(libxcp_measurement_adapter PRIVATE /utf-8 /W4)
else()
    target_compile_options(libxcp_measurement_adapter PRIVATE -Wall -Wextra)
endif()
