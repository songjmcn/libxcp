# =============================================================================
# a2lbridge —— A2L 桥接层对象库（并入唯一 A2L 动态库 libxcp_a2l）
#
# 边界纪律（P9 断言，CI 强制）：
#   - 公开头（include/）禁止 #include <a2l/...>；实现（src/）允许直接使用上游
#     a2llib 头（装载器 a2l_loader.hpp 内联实现需要，不再有跨 DLL 的 DTO 边界）；
#   - 主库 libxcp 禁止依赖本目标（对等库，方向只能是本库 → libxcp）。
# C++20 标准（主树一致），目标级覆盖父工程（上游 a2llib）的 C++23 目录默认值。
# 唯一挂载点 = thirdparty/a2l-sdk/CMakeLists.txt 的 add_subdirectory(a2lbridge)。
# =============================================================================

# OBJECT 库：仅编译，不单独产出 .a；对象文件由 libxcp_a2l SHARED 吞入。
add_library(libxcp_a2lbridge OBJECT
    src/a2l_result.cpp
    src/a2l_types.cpp
    src/compu_method_eval.cpp
    src/a2l_mapping.cpp
    src/a2l_loader.cpp
    src/a2l_database_impl.cpp
    src/if_data_xcp_impl.cpp
    src/daq_layout_impl.cpp
    src/record_layout_impl.cpp
    src/structure_layout.cpp
    src/a2l_bridge.cpp
)

target_compile_features(libxcp_a2lbridge PRIVATE cxx_std_20)
set_target_properties(libxcp_a2lbridge PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
    # 与 libxcp_a2l 一致的隐藏可见性：只有导出宏标注的 API 对外可见。
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(libxcp_a2lbridge
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# 仅用于本目标编译期取得上游 a2llib 头文件（PRIVATE；OBJECT 库的 usage
# requirements 不会经 $<TARGET_OBJECTS> 传播给消费者）。
target_link_libraries(libxcp_a2lbridge PRIVATE a2l Boost::locale)

# Windows 下公开头的导出宏方向：本库内编译对象时即 dllexport。
target_compile_definitions(libxcp_a2lbridge PRIVATE LIBXCP_A2L_BUILDING_DLL)

# P9 隔离断言（设计文档 §5.3）：桥接层**公开头**禁止直接包含上游 a2llib 头文件。
# src/ 允许（对象库与最终 DLL 同库实现，不再是跨 DLL 边界）。
file(GLOB_RECURSE _a2lbridge_headers CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/include/*")
foreach(_src IN LISTS _a2lbridge_headers)
    file(READ "${_src}" _content)
    if(_content MATCHES "#include[ \t]*[<\"]a2l/")
        message(FATAL_ERROR "P9 隔离断言失败：${_src} 直接包含了上游 a2llib 头文件")
    endif()
endforeach()

if(MSVC)
    target_compile_options(libxcp_a2lbridge PRIVATE /utf-8 /W4)
else()
    target_compile_options(libxcp_a2lbridge PRIVATE -Wall -Wextra)
endif()
