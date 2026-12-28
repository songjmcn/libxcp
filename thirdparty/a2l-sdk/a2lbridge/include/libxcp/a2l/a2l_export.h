/**
 * @file a2l_export.h
 * @brief libxcp_a2l 动态库的符号导出宏（Windows / Linux / macOS）。
 *
 * 本库是 A2L 场景唯一需要随下游分发的 A2L 动态库：桥接层 + 适配层 + 上游 a2l
 * 已合成一个 SHARED 目标。导出宏只在库内定义 LIBXCP_A2L_BUILDING_DLL（见
 * libxcp_a2l 的 PRIVATE 编译定义），消费方只需包含公开头并链接 libxcp::a2l。
 */
#ifndef LIBXCP_A2L_A2L_EXPORT_H_
#define LIBXCP_A2L_A2L_EXPORT_H_

#if defined(_WIN32)
#if defined(LIBXCP_A2L_BUILDING_DLL)
#define LIBXCP_A2L_API __declspec(dllexport)
#else
#define LIBXCP_A2L_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define LIBXCP_A2L_API __attribute__((visibility("default")))
#else
#define LIBXCP_A2L_API
#endif

#endif  // LIBXCP_A2L_A2L_EXPORT_H_
