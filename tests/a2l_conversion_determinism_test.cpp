// =============================================================================
// a2l_conversion_determinism_test.cpp —— 蓝军整改 B7：跨模块同名 COMPU_METHOD
//
// 依据 docs/review/BLUE-TEAM-REVIEW-2.0.0.md B7：conversions_ 原先按上游
// unordered_map 的遍历顺序 first-wins，跨模块同名 COMPU_METHOD 的胜者随
// 哈希布局漂移（同一文件多次加载可能得到不同换算系数）。修复后按
// (模块名, 方法名) 字典序排序再 first-wins：字典序最小的模块名恒胜，
// 与声明顺序、哈希布局、加载次数无关。GetConversion 公开签名不变。
//
// A2lLoader 是内部符号（未从 libxcp_a2l 导出），故本用例仿 A2lIncludeLogTest
// 先例直接链接桥接层对象库 libxcp_a2lbridge 与上游静态目标 a2l。
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "a2l_loader.hpp"

namespace {

using calmcar::xcp::a2l::A2lLoader;
using calmcar::xcp::a2l::ConversionKindSnapshot;
using calmcar::xcp::a2l::ConversionSnapshot;
using calmcar::xcp::a2l::ErrorCode;

/// @brief 本测试专用的临时语料目录
std::filesystem::path CorpusDir() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "libxcp_conversion_determinism";
    std::filesystem::create_directories(dir);
    return dir;
}

/**
 * @brief 生成一个含同名 CM_SHARED 与独有换算方法的模块文本
 * @param module_name 模块名（决定字典序胜者）
 * @param shared_factor CM_SHARED 的 LINEAR factor
 * @param shared_offset CM_SHARED 的 LINEAR offset
 * @param unique_name 该模块独有的换算方法名
 * @param unique_factor 独有方法的 LINEAR factor
 * @return 模块文本（/begin MODULE ... /end MODULE）
 */
std::string MakeModule(const std::string& module_name, double shared_factor,
                       double shared_offset, const std::string& unique_name,
                       double unique_factor) {
    std::string text = "/begin MODULE " + module_name + " \"\"\n";
    text += R"ASAP2(/begin MOD_COMMON ""
  BYTE_ORDER MSB_LAST
  DATA_SIZE 8
  ALIGNMENT_BYTE 1
  ALIGNMENT_WORD 2
  ALIGNMENT_LONG 4
/end MOD_COMMON
)ASAP2";
    text += "/begin COMPU_METHOD CM_SHARED \"shared\" LINEAR \"%6.2\" \"V\"\n";
    text += "COEFFS_LINEAR " + std::to_string(shared_factor) + " " +
            std::to_string(shared_offset) + "\n";
    text += "/end COMPU_METHOD\n";
    text += "/begin COMPU_METHOD " + unique_name +
            " \"unique\" LINEAR \"%6.2\" \"A\"\n";
    text += "COEFFS_LINEAR " + std::to_string(unique_factor) + " 0.0\n";
    text += "/end COMPU_METHOD\n";
    text += "/end MODULE\n";
    return text;
}

/**
 * @brief 写入两模块同名换算语料
 * @param name 文件名
 * @param aaa_first true=AaaModule 声明在前；false=ZzzModule 在前
 * @return 语料完整路径；写失败时记录断言失败并返回空路径
 * @details AaaModule 的 CM_SHARED 系数 (2.0, 10.0)，ZzzModule 为 (3.0, 20.0)；
 *          字典序 AaaModule < ZzzModule，故无论声明顺序如何恒应取 Aaa 系数。
 */
std::filesystem::path WriteConvCorpus(const std::string& name, bool aaa_first) {
    const std::string aaa =
        MakeModule("AaaModule", 2.0, 10.0, "CM_ONLY_AAA", 5.0);
    const std::string zzz =
        MakeModule("ZzzModule", 3.0, 20.0, "CM_ONLY_ZZZ", 7.0);
    std::string text = "ASAP2_VERSION 1 71\n/begin PROJECT conv \"\"\n";
    text += aaa_first ? (aaa + zzz) : (zzz + aaa);
    text += "/end PROJECT\n";
    const std::filesystem::path file = CorpusDir() / name;
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        ADD_FAILURE() << "无法写入测试 A2L：" << file;
        return {};
    }
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    return file;
}

/**
 * @brief 加载语料并断言 CM_SHARED 恒取字典序最小模块（AaaModule）的系数
 * @param file 语料路径
 */
void ExpectAaaWins(const std::filesystem::path& file) {
    A2lLoader loader;
    ASSERT_EQ(loader.Load(file.string(), false), ErrorCode::Ok);
    ConversionSnapshot snapshot;
    ASSERT_EQ(loader.GetConversion("CM_SHARED", &snapshot), ErrorCode::Ok);
    EXPECT_EQ(snapshot.kind, ConversionKindSnapshot::kLinear);
    EXPECT_DOUBLE_EQ(snapshot.coeffs.c, 2.0)
        << "同名换算胜者漂移：应恒为 AaaModule 的 factor";
    EXPECT_DOUBLE_EQ(snapshot.coeffs.o, 10.0)
        << "同名换算胜者漂移：应恒为 AaaModule 的 offset";
    // unit 取自 REF_UNIT（本语料未声明 → 空串），与 B7 判定无关，不作断言
}

}  // namespace

/// @brief AaaModule 声明在前：CM_SHARED 取 Aaa 系数（2.0, 10.0）
TEST(A2lConversionDeterminism, ModuleOrderAaaFirst) {
    const auto file = WriteConvCorpus("b7_aaa_first.a2l", true);
    ASSERT_FALSE(file.empty());
    ExpectAaaWins(file);
}

/// @brief ZzzModule 声明在前：胜者仍须是 AaaModule（与声明顺序无关）
TEST(A2lConversionDeterminism, ModuleOrderZzzFirst) {
    const auto file = WriteConvCorpus("b7_zzz_first.a2l", false);
    ASSERT_FALSE(file.empty());
    ExpectAaaWins(file);
}

/// @brief 两种声明顺序各重复加载 5 次：结果逐次稳定（哈希布局不漂移）
TEST(A2lConversionDeterminism, RepeatedLoadsStable) {
    const auto aaa_file = WriteConvCorpus("b7_repeat_aaa.a2l", true);
    const auto zzz_file = WriteConvCorpus("b7_repeat_zzz.a2l", false);
    ASSERT_FALSE(aaa_file.empty());
    ASSERT_FALSE(zzz_file.empty());
    for (int round = 0; round < 5; ++round) {
        SCOPED_TRACE("round " + std::to_string(round));
        ExpectAaaWins(aaa_file);
        ExpectAaaWins(zzz_file);
    }
}

/// @brief 独有方法名不受排序影响：各模块独有换算仍可精确查询
TEST(A2lConversionDeterminism, UniqueNamesUnaffected) {
    const auto file = WriteConvCorpus("b7_unique.a2l", false);
    ASSERT_FALSE(file.empty());
    A2lLoader loader;
    ASSERT_EQ(loader.Load(file.string(), false), ErrorCode::Ok);
    ConversionSnapshot snapshot;
    ASSERT_EQ(loader.GetConversion("CM_ONLY_AAA", &snapshot), ErrorCode::Ok);
    EXPECT_DOUBLE_EQ(snapshot.coeffs.c, 5.0);
    ASSERT_EQ(loader.GetConversion("CM_ONLY_ZZZ", &snapshot), ErrorCode::Ok);
    EXPECT_DOUBLE_EQ(snapshot.coeffs.c, 7.0);
    // 未知名仍按 NotFound 拒绝（查询语义不变）
    EXPECT_EQ(loader.GetConversion("NO_SUCH_CM", &snapshot),
              ErrorCode::NotFound);
}