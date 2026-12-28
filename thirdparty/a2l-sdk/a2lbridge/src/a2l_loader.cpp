// =============================================================================
// a2l_loader.cpp —— B-18 include 图预扫描（循环检测 + 深度≤32 + 根目录约束）
//
// 上游 A2lScanner::FixIncludeFile() 无循环/深度/越根保护（.a2l 递归 ParseFile
// 会在自包含场景栈溢出），因此在 ParseFile 之前拦截。与 a2l_loader.hpp 的
// 装载器分离：装载器在头内内联，预扫描辅助只在本 TU 可见。
// =============================================================================

#include "a2l_loader.hpp"

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace calmcar::xcp::a2l::detail {
namespace {

/**
 * @brief 剔除行注释与块注释（保留字符串字面量，其内可能含 include 路径）。
 * @details 引号状态跟踪（B1）：双引号串内不识别 // 与 /* 注释起始符——
 *          描述串里的 URL（如 "see http://example.com"）不再吞掉同行后续
 *          的 /include，循环 include 预扫描保护恢复生效。串内转义与上游
 *          词法（a2lflexer.l 的 string 规则）对齐：反斜杠连同其后一个字符
 *          原样保留（含 \" 与 \\）；串内连续两个双引号（""）视为转义引号，
 *          不闭串。未闭合的串保留到文件尾（与上游词法的宽容口径一致）。
 */
std::string StripLineAndBlockComments(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool in_line = false;
    bool in_block = false;
    bool in_string = false;  ///< B1：是否处于双引号描述串内
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char n = (i + 1 < text.size()) ? text[i + 1] : '\0';
        if (in_line) {
            if (c == '\n') {
                in_line = false;
                out.push_back('\n');
            }
            continue;
        }
        if (in_block) {
            if (c == '*' && n == '/') {
                in_block = false;
                ++i;
            }
            continue;
        }
        if (in_string) {
            // B1：串内一律按普通字符保留，不识别注释起始符
            if (c == '\\' && i + 1 < text.size()) {
                // 反斜杠转义：连同被转义字符原样保留（含 \" 与 \\）
                out.push_back(c);
                out.push_back(text[i + 1]);
                ++i;
            } else if (c == '"' && n == '"') {
                // "" 双引号转义：不闭串（上游 string 规则的 "" 分支）
                out.push_back(c);
                out.push_back(n);
                ++i;
            } else {
                if (c == '"') {
                    in_string = false;  // 描述串结束
                }
                out.push_back(c);
            }
            continue;
        }
        if (c == '"') {
            // B1：进入描述串，串内的 // 与 /* 不再是注释起始符
            in_string = true;
            out.push_back(c);
            continue;
        }
        if (c == '/' && n == '/') {
            in_line = true;
            ++i;
            continue;
        }
        if (c == '/' && n == '*') {
            in_block = true;
            ++i;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

/** @brief 读整个文件为字符串（二进制读入；失败返回 false）。 */
bool ReadWholeFile(const std::filesystem::path& p, std::string* out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return true;
}

/** @brief 从 "/include" 关键字后取下一条路径 token（跳过空白与引号）。 */
std::string ParseIncludeToken(const std::string& line, std::size_t from) {
    std::string token;
    std::size_t i = from + 8;  // 跳过 "/include" 本身
    while (
        i < line.size() &&
        (std::isspace(static_cast<unsigned char>(line[i])) || line[i] == '"')) {
        ++i;
    }
    while (i < line.size() &&
           !std::isspace(static_cast<unsigned char>(line[i])) &&
           line[i] != '"') {
        token.push_back(line[i]);
        ++i;
    }
    return token;
}

/** @brief target 是否位于 root 目录树内（weakly_canonical 后相对路径判定）。 */
bool IsWithinRoot(const std::filesystem::path& root,
                  const std::filesystem::path& target) {
    std::error_code ec;
    const std::filesystem::path rel =
        std::filesystem::relative(target, root, ec);
    if (ec) {
        return false;
    }
    const std::string s = rel.generic_string();
    return s.empty() || (s.rfind("../", 0) != 0 && s != "..");
}

/** @brief 取路径末段为窄字符串（错误消息拼接用；char8_t 无法与 char 相加）。 */
std::string PathNameUtf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.filename().u8string();
    return std::string(u8.begin(), u8.end());
}

/**
 * @brief 取路径全名为窄字符串（批次12：结构化 include 链用，UTF-8）。
 * @details 与 `PathNameUtf8` 同样做 char8_t→char 收窄，但保留目录部分，
 *          使同名不同目录的 include 可被消费方区分（B-18 结构化价值所在）。
 */
std::string PathFullUtf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

/**
 * @brief 输出结构化 include 链（批次12，`IDoc::LastErrorChain` 的数据源）。
 * @param out 输出向量（空指针时不做任何事）。
 * @param chain 当前递归链（主文件 → 当前文件）。
 * @param tail 链尾触发点；nullptr 表示链就到当前文件为止。
 */
void FillChainOut(std::vector<std::string>* out,
                  const std::vector<std::filesystem::path>& chain,
                  const std::filesystem::path* tail) {
    if (out == nullptr) {
        return;
    }
    out->clear();
    out->reserve(chain.size() + (tail != nullptr ? 1 : 0));
    for (const auto& node : chain) {
        out->push_back(PathFullUtf8(node));
    }
    if (tail != nullptr) {
        out->push_back(PathFullUtf8(*tail));
    }
}

/**
 * @brief 拼接完整 include 链文本（B-18 批次11：循环/深度错误的显示契约）。
 * @param chain 递归链（主文件 → 当前文件）。
 * @param tail 链尾文件（触发循环回指或深度超限的目标）。
 * @return 形如 `main.a2l -> a.a2l -> b.a2l -> a.a2l` 的箭头链。
 * @details B-19 下 message 仅作展示；业务逻辑仍只判 ErrorCode 不匹配文本。
 */
std::string FormatIncludeChain(const std::vector<std::filesystem::path>& chain,
                               const std::filesystem::path& tail) {
    std::string out;
    for (const auto& node : chain) {
        if (!out.empty()) {
            out += " -> ";
        }
        out += PathNameUtf8(node);
    }
    if (!out.empty()) {
        out += " -> ";
    }
    out += PathNameUtf8(tail);
    return out;
}

/** @brief 扩展名是否为 `.a2l`（大小写不敏感，与上游 FixIncludeFile 同口径）。 */
bool IsA2lPath(const std::filesystem::path& p) {
    const std::u8string ext = p.extension().u8string();
    if (ext.size() != 4) {
        return false;
    }
    return ext[0] == u8'.' && (ext[1] == u8'a' || ext[1] == u8'A') &&
           ext[2] == u8'2' && (ext[3] == u8'l' || ext[3] == u8'L');
}

/**
 * @brief 递归扫描 include 图（单一链式 DFS，chain 即当前路径）。
 *
 * @param current 当前文件（已 canonical 化）。
 * @param root 主 A2L 所在目录（canonical，越根约束基准）。
 * @param allow_outside 是否允许越根（B-18 默认禁止）。
 * @param chain 当前递归链（含 current），重复即循环。
 * @param depth 当前深度（主文件 = 1；>32 拒绝）。
 * @param err 失败信息输出。
 * @param err_line 失败相关行号（0=无信息）。
 * @param out_chain 结构化 include 链输出（批次12；四个失败点均填充）。
 * @param skipped 被跳过的 include 目标输出（v12；非 A2L 伴生文件缺失时
 *                上游会跳过该 include 并继续，此处留痕）。
 * @return true = 扫描通过；false = 存在循环/越根/超深。
 */
bool WalkIncludes(const std::filesystem::path& current,
                  const std::filesystem::path& root, bool allow_outside,
                  std::vector<std::filesystem::path>* chain, int depth,
                  std::string* err, std::uint32_t* err_line,
                  std::vector<std::string>* out_chain,
                  std::vector<std::string>* skipped) {
    constexpr int kMaxDepth = 32;  // B-18：最大深度 32
    if (depth > kMaxDepth) {
        *err = "include depth exceeds " + std::to_string(kMaxDepth) + ": " +
               PathNameUtf8(current);
        FillChainOut(out_chain, *chain, nullptr);
        return false;
    }
    std::string text;
    if (!ReadWholeFile(current, &text)) {
        return true;  // 读不到的文件交给上游报错
    }
    const std::string stripped = StripLineAndBlockComments(text);
    std::size_t line_no = 0;
    std::size_t pos = 0;
    while (pos < stripped.size()) {
        const std::size_t eol = stripped.find('\n', pos);
        const std::string line = stripped.substr(
            pos, eol == std::string::npos ? std::string::npos : eol - pos);
        ++line_no;
        const std::size_t hit = line.find("/include");
        if (hit != std::string::npos) {
            const std::string token = ParseIncludeToken(line, hit);
            if (!token.empty()) {
                std::filesystem::path child(token);
                if (!child.is_absolute()) {
                    child = current.parent_path() / child;
                }
                std::error_code ec;
                const std::filesystem::path canon =
                    std::filesystem::weakly_canonical(child, ec);
                const std::filesystem::path resolved =
                    ec ? child.lexically_normal() : canon;
                if (!allow_outside && !IsWithinRoot(root, resolved)) {
                    *err = "include escapes A2L root: " + token + " (from " +
                           PathNameUtf8(current) + ")";
                    *err_line = static_cast<std::uint32_t>(line_no);
                    // 批次12：链含越根目标（与 message 里的 token 同一文件）
                    FillChainOut(out_chain, *chain, &resolved);
                    return false;
                }
                for (const auto& seen : *chain) {
                    if (seen == resolved) {
                        // B-18 批次11：message 携带完整链（B-19 显示契约，
                        // 业务仍只判 ErrorCode 不匹配文本）
                        *err = "include cycle detected: " +
                               FormatIncludeChain(*chain, resolved);
                        *err_line = static_cast<std::uint32_t>(line_no);
                        // 批次12：链尾为回指节点（故链中必有重复项）
                        FillChainOut(out_chain, *chain, &resolved);
                        return false;
                    }
                }
                const bool target_present =
                    std::filesystem::exists(resolved) &&
                    std::filesystem::is_regular_file(resolved, ec);
                if (target_present) {
                    // B-18 深度检查放在父层（递归调用点），以便携带引发
                    // 超深的 /include 所在行号（入口层无行号信息）
                    if (depth + 1 > kMaxDepth) {
                        *err = "include depth exceeds " +
                               std::to_string(kMaxDepth) + ": " +
                               FormatIncludeChain(*chain, resolved);
                        *err_line = static_cast<std::uint32_t>(line_no);
                        FillChainOut(out_chain, *chain, &resolved);
                        return false;
                    }
                    chain->push_back(resolved);
                    const bool ok =
                        WalkIncludes(resolved, root, allow_outside, chain,
                                     depth + 1, err, err_line, out_chain,
                                     skipped);
                    chain->pop_back();
                    if (!ok) {
                        return false;
                    }
                } else if (skipped != nullptr && !IsA2lPath(resolved)) {
                    // 非 A2L 伴生文件缺失：上游 FixIncludeFile 会跳过该
                    // include 并继续解析（加载成功）。把"被跳过的事实"记下来，
                    // 否则调用方会以为解析出的是完整模型。
                    skipped->push_back(PathFullUtf8(resolved));
                }
                // 缺失/非常规 .a2l 不在此报错：交由上游 FixIncludeFile 原样报
            }
        }
        if (eol == std::string::npos) {
            break;
        }
        pos = eol + 1;
    }
    return true;
}

/**
 * @brief Load 前置的 include 图预扫描入口（B-18）。
 * @param main_path 主 A2L 文件（UTF-8 路径，已确认存在）。
 * @param allow_outside 是否允许 include 越根。
 * @param err 失败信息；@param err_line 失败相关行号。
 * @param out_chain 结构化 include 链（批次12；入口先清空，失败时由
 *                  `WalkIncludes` 填充）。
 * @param out_skipped 被跳过的 include 目标（v12；非 A2L 伴生文件缺失时
 *                    上游跳过该 include，此处留痕；入口先清空）。
 * @return true = 通过（或无 include）。
 */
bool PreScanIncludesImpl(const std::string& main_path, bool allow_outside,
                     std::string* err, std::uint32_t* err_line,
                     std::vector<std::string>* out_chain,
                     std::vector<std::string>* out_skipped) {
    if (out_chain != nullptr) {
        out_chain->clear();
    }
    if (out_skipped != nullptr) {
        out_skipped->clear();
    }
    try {
        std::error_code ec;
        const std::filesystem::path main_canon =
            std::filesystem::weakly_canonical(
                std::filesystem::u8path(main_path), ec);
        const std::filesystem::path start =
            ec ? std::filesystem::u8path(main_path).lexically_normal()
               : main_canon;
        const std::filesystem::path root = start.parent_path();
        std::vector<std::filesystem::path> chain{start};
        return WalkIncludes(start, root, allow_outside, &chain, 1, err,
                            err_line, out_chain, out_skipped);
    } catch (const std::exception& ex) {
        *err = std::string("include pre-scan failed: ") + ex.what();
        return false;
    }
}

}  // namespace

bool PreScanIncludes(const std::string& main_path, bool allow_outside,
                     std::string* err, std::uint32_t* err_line,
                     std::vector<std::string>* out_chain,
                     std::vector<std::string>* out_skipped) {
    return PreScanIncludesImpl(main_path, allow_outside, err, err_line,
                               out_chain, out_skipped);
}

}  // namespace calmcar::xcp::a2l::detail
