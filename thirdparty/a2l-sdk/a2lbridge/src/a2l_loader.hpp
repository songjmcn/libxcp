// =============================================================================
// a2l_loader.hpp —— 上游 a2l 解析装载器（原 liba2l.dll 的 Doc/ABI 边界退役）
//
// 装载器直接持有上游 A2lFile 与派生快照：include 图预扫描（B-18）→ 上游解析
// → 快照构建（a2l_mapping）。生命周期/进度/错误通道与 B-1～B-20 契约保持。
// 不再跨 DLL 传 DTO，也没有 ABI 版本校验（R5 的版本税随 liba2l.dll 一起退役）。
// =============================================================================

#ifndef LIBXCP_A2L_SRC_A2L_LOADER_HPP_
#define LIBXCP_A2L_SRC_A2L_LOADER_HPP_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "a2l/a2lfile.h"
#include "a2l/a2lproject.h"
#include "a2l/a2lstructs.h"
#include "a2l/characteristic.h"
#include "a2l/compumethod.h"
#include "a2l/computab.h"
#include "a2l/compuvtab.h"
#include "a2l/instance.h"
#include "a2l/measurement.h"
#include "a2l/module.h"
#include "a2l/recordlayout.h"
#include "a2l/structure.h"
#include "a2l/unit.h"
#include "a2l/xcp/commonparameters.h"
#include "a2l/xcp/daq.h"
#include "a2l/xcp/daqlist.h"
#include "a2l/xcp/event.h"
#include "a2l/xcp/protocollayer.h"
#include "a2l/xcp/timestamp.h"
#include "a2l/xcp/xcpdatablock.h"
#include "a2l/xcp/xcponudpip.h"

#include "a2l_mapping.hpp"

namespace calmcar::xcp::a2l::detail {

/**
 * @brief B-18 include 图预扫描（循环/深度≤32/根目录约束），定义见 a2l_loader.cpp
 */
bool PreScanIncludes(const std::string& main_path, bool allow_outside,
                     std::string* err, std::uint32_t* err_line,
                     std::vector<std::string>* out_chain,
                     std::vector<std::string>* out_skipped);

}  // namespace calmcar::xcp::a2l::detail

namespace calmcar::xcp::a2l {

/**
 * @class A2lLoader
 * @brief 上游 A2L 解析装载器：持有 A2lFile 与派生快照缓存。
 *
 * 线程模型（B-20/A-11）：Load 成功后快照不可变，查询接口可并发调用；
 * LoadAsync 期间不得调用查询接口（由消费方保证，不加锁）。
 */
class A2lLoader final {
public:
    A2lLoader() = default;

    /** @brief 析构时回收异步解析线程（若仍在运行则 join，避免悬挂）。 */
    ~A2lLoader() {
        if (parse_thread_.joinable()) {
            parse_thread_.join();
        }
    }

    // ------------------------------------------------------------------ 加载

    /** @brief 装载器语义：Load */
    ErrorCode Load(const std::string& file_path,
                   bool module_information_only) noexcept {
        return LoadInternal(file_path, module_information_only, nullptr);
    }

    /** @brief 装载器语义：LoadAsync */
    ErrorCode LoadAsync(
        const std::string& file_path, bool module_information_only,
        std::function<void(int)> progress_cb,
        std::function<void(int)> completed_cb) noexcept {
        if (!completed_cb) {
            SetError(ErrorCode::BadArgument, "completed callback required");
            return ErrorCode::BadArgument;
        }
        try {
            if (parse_thread_.joinable()) {
                parse_thread_.join();
            }
            // 后台线程复用同一内部加载流程。批次13：进度不再是"完成即 100"，
            // 而是**阶段进度**（见 IDoc::Progress 契约）——由解析线程在四个
            // 阶段边界发布，调用方可轮询 Progress() 或接收本回调。
            // 不用上游 AsynchParseFile（其自带线程，与本类线程重复），也不调用
            // 上游 ProgressInfo()（其内部解引用 ParseFile 的栈上 scanner，
            // 跨线程存在访问已销毁对象窗口）。
            async_path_ = file_path;
            async_module_only_ = module_information_only;
            progress_cb_local_ = std::move(progress_cb);
            completed_cb_local_ = std::move(completed_cb);
            parse_thread_ = std::thread([this] { RunAsyncParse(); });
            return ErrorCode::Ok;
        } catch (const std::exception& ex) {
            SetError(ErrorCode::Internal, ex.what());
            return ErrorCode::Internal;
        } catch (...) {
            SetError(ErrorCode::Internal, "unknown exception");
            return ErrorCode::Internal;
        }
    }

    // ---------------------------------------------------- 加载期配置（批次10）

    /**
     * @brief 同步/异步共用的加载流程（批次13：内建阶段进度发布）。
     * @param file_path UTF-8 路径。
     * @param module_information_only 快速模式开关。
     * @param progress_cb 阶段进度回调（同步路径传 nullptr）。
     * @return 与 IDoc::Load 相同的错误码。
     */
    ErrorCode LoadInternal(const std::string& file_path,
                           bool module_information_only,
                           const std::function<void(int)>& progress_cb) {
        try {
            ResetState();
            PublishProgressTo(progress_cb, kProgressStageAccepted);
            file_ = std::make_unique<::a2l::A2lFile>();
            file_->Filename(file_path);
            file_->ParserType(
                module_information_only
                    ? ::a2l::A2lParserType::PARSE_MODULE_INFORMATION_ONLY
                    : ::a2l::A2lParserType::FULL_PARSING);
            // 预读检查：给缺失文件一个明确的 IoError，而不是上游泛化异常文本
            std::error_code ec;
            if (!std::filesystem::exists(std::filesystem::u8path(file_path),
                                         ec)) {
                SetError(ErrorCode::IoError, "file not found: " + file_path);
                return ErrorCode::IoError;
            }
            // B-18 include 图预扫描（循环/深度/越根在上游解析前拦截，
            // 因为上游 FixIncludeFile 对 .a2l 递归 ParseFile 无任何保护）
            std::string include_err;
            std::uint32_t include_line = 0;
            std::vector<std::string> include_chain;
            std::vector<std::string> skipped_includes;
            if (!detail::PreScanIncludes(file_path, allow_include_outside_root_,
                                 &include_err, &include_line, &include_chain,
                                 &skipped_includes)) {
                SetError(ErrorCode::ParseFailed, include_err, include_line);
                // 批次12：结构化链单独存放（仅预扫描错误携带；ClearError
                // 与成功路径一并复位）
                last_include_chain_ = std::move(include_chain);
                return ErrorCode::ParseFailed;
            }
            // v12：预扫描记下的"被跳过的 include"随本次加载一起发布
            skipped_includes_ = std::move(skipped_includes);
            PublishProgressTo(progress_cb, kProgressStagePreScan);
            if (!file_->ParseFile()) {
                const std::uint32_t line =
                    file_->LineNo() > 0
                        ? static_cast<std::uint32_t>(file_->LineNo())
                        : 0;
                SetError(ErrorCode::ParseFailed,
                         "parse failed at line " +
                             std::to_string(file_->LineNo()) + ": " +
                             file_->LastError(),
                         line);
                return ErrorCode::ParseFailed;
            }
            PublishProgressTo(progress_cb, kProgressStageParsed);
            BuildSnapshots();
            loaded_ = true;
            PublishProgressTo(progress_cb, kProgressStageDone);
            ClearError();
            return ErrorCode::Ok;
        } catch (const std::exception& ex) {
            SetError(ErrorCode::Internal, ex.what());
            return ErrorCode::Internal;
        } catch (...) {
            SetError(ErrorCode::Internal, "unknown exception");
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：SetActiveModule */
    void SetActiveModule(const std::string& module_name) noexcept {
        active_module_ = module_name;
    }

    /** @brief 装载器语义：AllowIncludeOutsideRoot */
    void AllowIncludeOutsideRoot(bool allow) noexcept {
        allow_include_outside_root_ = allow;
    }

    // ------------------------------------------------------------------ 查询

    /** @brief 装载器语义：LastError */
    const char* LastError() const noexcept {
        return last_error_.c_str();
    }

    /** @brief 装载器语义：LastErrorCode */
    ErrorCode LastErrorCode() const noexcept { return last_code_; }

    /** @brief 装载器语义：LastErrorLine */
    std::uint32_t LastErrorLine() const noexcept {
        return last_error_line_;
    }

    /** @brief 装载器语义：LastErrorChain */
    ErrorCode LastErrorChain(
        std::vector<std::string>* out) const noexcept {
        if (out == nullptr) {
            // 查询方法不得改写错误通道（LastError/LastErrorCode 保持原值）
            return ErrorCode::BadArgument;
        }
        try {
            *out = last_include_chain_;
        } catch (...) {
            // 分配失败：清空输出并以 kInternal 如实报告
            out->clear();
            return ErrorCode::Internal;
        }
        return ErrorCode::Ok;
    }

    /** @brief 装载器语义：ListSkippedIncludes */
    ErrorCode ListSkippedIncludes(
        std::vector<std::string>* out) const noexcept {
        if (out == nullptr) {
            // 查询方法不得改写错误通道（LastError/LastErrorCode 保持原值）
            return ErrorCode::BadArgument;
        }
        try {
            *out = skipped_includes_;
        } catch (...) {
            out->clear();
            return ErrorCode::Internal;
        }
        return ErrorCode::Ok;
    }

    /** @brief 装载器语义：Progress */
    int Progress() const noexcept {
        return progress_.load(std::memory_order_acquire);
    }

    /** @brief 装载器语义：ModuleCount */
    std::size_t ModuleCount() const noexcept {
        if (!loaded_ || !file_) {
            return 0;
        }
        return file_->Project().Modules().size();
    }

    /** @brief 装载器语义：ListSymbols */
    ErrorCode ListSymbols(std::vector<SymbolSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            *out = symbols_;  // 快照整体拷贝（R3）
            return ErrorCode::Ok;
        } catch (...) {
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：FindSymbol */
    ErrorCode FindSymbol(const std::string& qualified_or_unique_name,
                         SymbolSnapshot* out) const noexcept {
        if (out == nullptr || qualified_or_unique_name.empty()) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            const auto pos = qualified_or_unique_name.find("::");
            if (pos != std::string::npos) {
                // 限定名 module::symbol —— 精确命中
                const std::string mod = qualified_or_unique_name.substr(0, pos);
                const std::string sym =
                    qualified_or_unique_name.substr(pos + 2);
                for (const auto& s : symbols_) {
                    if (s.module_name == mod && s.name == sym) {
                        *out = s;
                        return ErrorCode::Ok;
                    }
                }
                return ErrorCode::NotFound;
            }
            // 裸名：全局唯一才允许（B-13），多义报错不猜测
            const SymbolSnapshot* hit = nullptr;
            int count = 0;
            for (const auto& s : symbols_) {
                if (s.name == qualified_or_unique_name) {
                    hit = &s;
                    ++count;
                }
            }
            if (count == 0) {
                return ErrorCode::NotFound;
            }
            if (count > 1) {
                return ErrorCode::AmbiguousName;
            }
            *out = *hit;
            return ErrorCode::Ok;
        } catch (...) {
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：GetIfDataXcp */
    ErrorCode GetIfDataXcp(IfDataXcpSnapshot* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            *out = if_data_xcp_;
            if (out->ambiguous) {
                // B-17：多 MODULE 同时声明且未指定 active_module ——
                // 不静默取首个
                return ErrorCode::AmbiguousName;
            }
            return out->present ? ErrorCode::Ok : ErrorCode::NotFound;
        } catch (...) {
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：ListDaqLists */
    ErrorCode ListDaqLists(
        std::vector<DaqListSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            *out = daq_lists_;
            return ErrorCode::Ok;
        } catch (...) {
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：ListStructures */
    ErrorCode ListStructures(
        std::vector<StructInfoSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            // 先 TYPEDEF（按 MODULE,名升序），后 INSTANCE（同序）；
            // 两个快照在 BuildSnapshots 里已排序，此处只做拼接。
            out->clear();
            out->reserve(typedef_structs_.size() + instances_.size());
            for (const StructInfoSnapshot& d : typedef_structs_) {
                out->push_back(d);
            }
            for (const StructInfoSnapshot& d : instances_) {
                out->push_back(d);
            }
            return ErrorCode::Ok;
        } catch (...) {
            // 分配失败：清空输出并如实报告（不返回半截快照）
            out->clear();
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：ListTypedefMeasurements */
    ErrorCode ListTypedefMeasurements(
        std::vector<TypedefMeasurementSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            // BuildSnapshots 已按 (MODULE, 名) 升序，此处仅拷贝。
            *out = typedef_measurements_;
            return ErrorCode::Ok;
        } catch (...) {
            out->clear();
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：ListTypedefCharacteristics */
    ErrorCode ListTypedefCharacteristics(
        std::vector<TypedefCharacteristicSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            *out = typedef_characteristics_;
            return ErrorCode::Ok;
        } catch (...) {
            out->clear();
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：ListMemorySegments */
    ErrorCode ListMemorySegments(
        std::vector<MemorySegmentSnapshot>* out) const noexcept {
        if (out == nullptr) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            *out = memory_segments_;
            return ErrorCode::Ok;
        } catch (...) {
            out->clear();
            return ErrorCode::Internal;
        }
    }

    /** @brief 装载器语义：GetConversion */
    ErrorCode GetConversion(const std::string& compu_method_name,
                            ConversionSnapshot* out) const noexcept {
        if (out == nullptr || compu_method_name.empty()) {
            return ErrorCode::BadArgument;
        }
        if (!loaded_) {
            return ErrorCode::NotReady;
        }
        try {
            for (const auto& kv : conversions_) {
                if (kv.first == compu_method_name) {
                    *out = kv.second;
                    return ErrorCode::Ok;
                }
            }
            return ErrorCode::NotFound;
        } catch (...) {
            return ErrorCode::Internal;
        }
    }


private:
    /** 清空一次加载产生的全部状态。 */
    void ResetState() noexcept {
        loaded_ = false;
        progress_.store(0, std::memory_order_release);
        symbols_.clear();
        typedef_structs_.clear();
        instances_.clear();
        typedef_measurements_.clear();
        typedef_characteristics_.clear();
        memory_segments_.clear();
        daq_lists_.clear();
        conversions_.clear();
        if_data_xcp_ = {};
        last_include_chain_.clear();
        skipped_includes_.clear();
        file_.reset();
    }

    /**
     * @brief 发布阶段进度并回调调用方进度钩子（批次13）。
     * @param cb 进度回调（可空；同步路径恒空）。
     * @param percent 阶段对应的百分比。
     * @details 进度值存 `std::atomic<int>`：异步解析线程写、调用方线程读，
     *          二者无数据竞争（阶段常量见类内 kProgressStage* 定义）。
     */
    void PublishProgressTo(const std::function<void(int)>& cb, int percent) {
        progress_.store(percent, std::memory_order_release);
        if (cb) {
            cb(percent);
        }
    }

    /**
     * @brief 记录错误码与文本。
     * @param code 错误码；@param msg 文本；@param line 行号（0=无信息，
     * 消费方仅在 >0 时填 Error.line，B-19）。
     */
    void SetError(ErrorCode code, const std::string& msg,
                  std::uint32_t line = 0) {
        last_code_ = code;
        last_error_ = msg;
        last_error_line_ = line;
    }

    /** 清除错误状态。 */
    void ClearError() {
        last_code_ = ErrorCode::Ok;
        last_error_.clear();
        last_error_line_ = 0;
        // 批次12：成功路径同样复位结构化链，避免残留上一次加载的链
        last_include_chain_.clear();
    }

    /**
     * @brief 异步线程体：跑内部加载流程（带阶段进度回调）并把结果码回抛完成回调。
     * @details B2：完成回调调用包 try/catch——本线程体是 noexcept，回调内
     *          抛出的异常一旦穿越将直接 std::terminate 整个进程；桥接层已
     *          对用户回调做异常防护，此处为纵深防御（任何消费方的回调都
     *          不得使装载器线程崩溃）。异常吞掉后照常复位回调持有。
     */
    void RunAsyncParse() noexcept {
        ErrorCode code = ErrorCode::Internal;
        try {
            code = LoadInternal(async_path_, async_module_only_,
                                progress_cb_local_);
        } catch (...) {
            code = ErrorCode::Internal;
        }
        if (completed_cb_local_) {
            // B2：回调异常绝不外抛（noexcept 线程体，见上）
            try {
                completed_cb_local_(static_cast<int>(code));
            } catch (...) {
            }
        }
        completed_cb_local_ = nullptr;
        progress_cb_local_ = nullptr;
    }

    /** 解析成功后构建全部 DTO 快照（排序保证确定性，B-20 不可变快照）。 */
    void BuildSnapshots() {
        ::a2l::A2lProject& project = file_->Project();
        // B-17：先收集所有含有效 IF_DATA 块的 MODULE（unordered_map 顺序
        // 不稳定，但选择只依赖"恰好一个"或"按名精确匹配"，不依赖顺序）
        std::vector<const ::a2l::Module*> if_data_candidates;
        /**
         * @brief B7：带模块归属的 COMPU_METHOD 候选（确定性 first-wins 用）。
         * @details 上游 Modules()/CompuMethods() 均为 unordered_map，迭代
         *          顺序不稳定；跨模块同名方法不能在遍历中直接取首个，
         *          先收集候选，循环结束后按模块名升序排序再取首个。
         */
        struct ConversionCandidate {
            std::string module_name;      ///< 所属 MODULE 名（排序主键）
            std::string name;             ///< COMPU_METHOD 名
            const ::a2l::CompuMethod* cm; ///< 上游方法对象（保证非空）
            const ::a2l::Module* module;  ///< 所属 MODULE（BuildConversion 需要）
        };
        /// @brief B7：全部 COMPU_METHOD 候选（循环后排序，胜者确定）
        std::vector<ConversionCandidate> conversion_candidates;
        for (const auto& [mod_name, module_ptr] : project.Modules()) {
            if (!module_ptr) {
                continue;
            }
            const ::a2l::Module& module = *module_ptr;
            // MEASUREMENT
            for (const auto& [name, m] : module.Measurements()) {
                if (m) {
                    symbols_.push_back(detail::BuildMeasurementSymbol(*m, module));
                }
            }
            // CHARACTERISTIC
            for (const auto& [name, c] : module.Characteristics()) {
                if (c) {
                    symbols_.push_back(detail::BuildCharacteristicSymbol(*c, module));
                }
            }
            // COMPU_METHOD 全量快照（bridge 可按名二次查询）。
            // B7：此处只收集带模块归属的候选，确定性 first-wins 在循环后
            // 统一做（旧实现按 unordered_map 迭代顺序取首个，跨模块同名
            // 方法的胜者不确定）。
            for (const auto& [name, cm] : module.CompuMethods()) {
                if (cm) {
                    conversion_candidates.push_back(ConversionCandidate{
                        module.Name(), name, cm.get(), &module});
                }
            }
            // TYPEDEF_STRUCTURE / INSTANCE 元数据（批次13，B-12）：
            // 只采集声明本身，不参与寻址与换算；容器为空时自然得空快照。
            for (const auto& [name, st] : module.TypedefStructures()) {
                if (st) {
                    typedef_structs_.push_back(detail::BuildStructureInfo(*st, module));
                }
            }
            for (const auto& [name, in] : module.Instances()) {
                if (in) {
                    instances_.push_back(detail::BuildInstanceInfo(*in, module));
                }
            }
            // MEMORY_SEGMENT 的静态地址范围与 XCP PAG
            // 声明，供bridge做唯一地址归属及权限门。
            for (const ::a2l::A2lMemorySegment& segment :
                 module.ModPar().MemorySegmentList) {
                memory_segments_.push_back(
                    detail::BuildMemorySegmentSnapshot(segment, module));
            }
            // TYPEDEF_MEASUREMENT 事实（批次18，STRUCTLEAF 16-A）：
            // 结构体成员（如 XCPlite 的 M_word_field）引用的标量类型定义；
            // 只存上游事实，叶子展开归桥接层 resolver。
            for (const auto& [name, tm] : module.TypedefMeasurements()) {
                if (tm) {
                    typedef_measurements_.push_back(
                        detail::BuildTypedefMeasurementSnapshot(*tm, module));
                }
            }
            // TYPEDEF_CHARACTERISTIC 独立快照保留 VALUE/CURVE
            // 类型语义及轴信息。
            for (const auto& [name, tc] : module.TypedefCharacteristics()) {
                if (tc) {
                    typedef_characteristics_.push_back(
                        detail::BuildTypedefCharacteristicSnapshot(*tc, module));
                }
            }
            if (detail::FindXcpBlock(module, /*want_plus=*/true) != nullptr ||
                detail::FindXcpBlock(module, /*want_plus=*/false) != nullptr) {
                if_data_candidates.push_back(&module);
            }
        }
        // B7：跨模块同名 COMPU_METHOD 按模块名升序确定性 first-wins——
        // 排序后字典序最小的模块名恒胜，与哈希桶顺序/声明顺序无关；
        // GetConversion 公开签名不变（仍按裸名查询）。
        std::sort(conversion_candidates.begin(), conversion_candidates.end(),
                  [](const ConversionCandidate& a, const ConversionCandidate& b) {
                      if (a.module_name != b.module_name) {
                          return a.module_name < b.module_name;
                      }
                      return a.name < b.name;
                  });
        for (const ConversionCandidate& cand : conversion_candidates) {
            if (conversions_.find(cand.name) == conversions_.end()) {
                conversions_.emplace(cand.name,
                                     detail::BuildConversion(cand.cm, *cand.module));
            }
        }
        // B-17 IF_DATA 来源选择：指定 active_module 则精确匹配；未指定时
        // 恰一个候选才自动选中，多个候选标记 ambiguous（GetIfDataXcp 返回
        // kAmbiguousName，绝不静默取首个）。
        const ::a2l::Module* chosen = nullptr;
        if (!active_module_.empty()) {
            for (const ::a2l::Module* m : if_data_candidates) {
                if (m->Name() == active_module_) {
                    chosen = m;
                    break;
                }
            }
        } else if (if_data_candidates.size() == 1) {
            chosen = if_data_candidates[0];
        } else if (if_data_candidates.size() > 1) {
            if_data_xcp_.ambiguous = true;  // present 保持 false
        }
        if (chosen != nullptr) {
            ExtractIfDataXcp(*chosen);
        }
        // 确定性排序（上游 unordered_map 迭代顺序不稳定）
        std::sort(symbols_.begin(), symbols_.end(),
                  [](const SymbolSnapshot& a, const SymbolSnapshot& b) {
                      if (a.module_name != b.module_name)
                          return a.module_name < b.module_name;
                      return a.name < b.name;
                  });
        // STRUCTURE 快照同样确定性排序（ListStructures 先 TYPEDEF 后 INSTANCE）
        const auto by_module_then_name = [](const StructInfoSnapshot& a,
                                            const StructInfoSnapshot& b) {
            if (a.module_name != b.module_name)
                return a.module_name < b.module_name;
            return a.name < b.name;
        };
        std::sort(typedef_structs_.begin(), typedef_structs_.end(),
                  by_module_then_name);
        std::sort(instances_.begin(), instances_.end(), by_module_then_name);
        // typedef 与 MEMORY_SEGMENT 快照按 (MODULE, 名) 稳定排序。
        const auto by_typed_module_then_name = [](const auto& a,
                                                  const auto& b) {
            if (a.module_name != b.module_name) {
                return a.module_name < b.module_name;
            }
            return a.name < b.name;
        };
        std::sort(typedef_measurements_.begin(), typedef_measurements_.end(),
                  by_typed_module_then_name);
        std::sort(typedef_characteristics_.begin(),
                  typedef_characteristics_.end(), by_typed_module_then_name);
        std::sort(memory_segments_.begin(), memory_segments_.end(),
                  by_typed_module_then_name);
    }

    /**
     * @brief 从选定模块提取 IF_DATA（§6.3-A 选块 + 冲突比对 + DAQ 快照）。
     * @param module 已经 B-17 选定的 MODULE。
     */
    void ExtractIfDataXcp(const ::a2l::Module& module) {
        // §6.3-A：XCPplus 在任何位置优先于 plain XCP（两遍搜索）
        const ::a2l::xcp::XcpDataBlock* plus = detail::FindXcpBlock(module, true);
        const ::a2l::xcp::XcpDataBlock* plain = detail::FindXcpBlock(module, false);
        const ::a2l::xcp::XcpDataBlock* chosen = (plus != nullptr) ? plus : plain;
        if (chosen == nullptr) {
            return;  // 理论不可达（候选已保证有有效块），防御性保留
        }

        if_data_xcp_.present = true;
        if_data_xcp_.from_xcp_plus = (chosen == plus);
        if_data_xcp_.module_name = module.Name();
        FillIfDataFromBlock(*chosen, &if_data_xcp_,
                            /*with_daq_lists=*/true);

        // §6.3-A：两块并存时对同参数差异生成 Info 级记录（以 XCPplus 为准）
        if (plus != nullptr && plain != nullptr) {
            IfDataXcpSnapshot plain_dto;
            FillIfDataFromBlock(*plain, &plain_dto, /*with_daq_lists=*/false);
            detail::DiffIfData(plain_dto, if_data_xcp_, &if_data_xcp_.plus_conflicts);
        }
    }

    /**
     * @brief 单个 XCP 块 → DTO 快照（公共参数 + 能力 + 事件 + 可选 DAQ 列表）。
     * @param blk 上游块。@param dto 目标 DTO（调用方已置
     * present/module_name）。
     * @param with_daq_lists 是否把预定义 DAQ_LIST 追加进 daq_lists_
     *        （冲突比对的临时填充为 false，避免重复追加）。
     */
    void FillIfDataFromBlock(const ::a2l::xcp::XcpDataBlock& blk,
                             IfDataXcpSnapshot* dto, bool with_daq_lists) {
        const ::a2l::xcp::CommonParameters& cp = blk.GetCommonParameters();
        if (const auto* pl = cp.GetProtocolLayer(); pl != nullptr) {
            dto->protocol_version = pl->GetVersion();
            dto->max_cto = pl->GetMaxCto();
            dto->max_dto = pl->GetMaxDto();
            dto->byte_order =
                pl->GetByteOrder() == ::a2l::xcp::ByteOrder::BYTE_ORDER_MSB_FIRST
                    ? ByteOrderSnapshot::kMsbFirst
                    : ByteOrderSnapshot::kMsbLast;
            dto->default_byte_order =
                static_cast<std::uint8_t>(pl->GetByteOrder());
            dto->address_granularity =
                static_cast<std::uint8_t>(pl->GetAddressGranularity());
            // 批次10（§6.1 数据补全）：t1..t7、可选命令码、Seed&Key、ECU 状态
            for (std::size_t i = 0; i < dto->timers.size(); ++i) {
                dto->timers[i] =
                    pl->GetTimer(static_cast<::a2l::xcp::ProtocolTimer>(i));
            }
            for (const auto cmd : pl->GetOptionalCommands()) {
                dto->optional_commands.push_back(
                    static_cast<std::uint8_t>(cmd));
            }
            dto->seed_and_key_function = pl->GetSeedAndKeyFunction();
            dto->has_ecu_states = !pl->GetEcuStates().empty();
        }
        dto->transport = detail::PickTransport(blk);
        // ---- v10（历史遗漏项 L-C）：逐实例、逐类别的端点列表 ----
        //
        // v9 只把**首个**实例摊平成 `endpoint_*`，且只导出 `transport` 选中的
        // 那一个类别，于是两件事同时丢失：
        //   1. 同类多实例——第二个端点的端口/主机/对齐/版本在 SDK 边界即消失，
        //      消费方的"多实例 fail closed"因而永远看不到第二个实例；
        //   2. 跨类并存——同一个 IF_DATA 里既有 XCP_ON_TCP_IP 又有 XCP_ON_UDP_IP
        //      时，未选中那个类别的端点事实整类丢失（旧实现只看 `transport`）。
        // v10 起 `endpoints` 收两类端点的全部实例，每个端点自带 `transport`
        // 类别；旧 `endpoint_*` 继续镜像**首个**端点（也就是 v9 里 `transport`
        // 选中的那一类），使既有消费方的行为逐位不变。
        //
        // 上游两类端点的访问器签名一致（GetPort/GetHostName/GetAddress/
        // GetIpv6/GetPacketAlignment/IsAlignmentDeclared/GetSubCmds/GetVersion），
        // 仅子命令枚举类型不同，故用泛型 lambda 复用填充逻辑。
        const auto fill_endpoint = [](IfDataXcpEndpointSnapshot& target,
                                      const auto& source,
                                      XcpTransportSnapshot transport) {
            target.transport = transport;
            target.port = source.GetPort();
            target.host_name = source.GetHostName();
            target.ipv4_address = source.GetAddress();
            target.ipv6_address = source.GetIpv6();
            // 原码透传，不做 8/16/32 换算（换算归桥接层，§4.3）。
            target.packet_alignment =
                static_cast<std::uint8_t>(source.GetPacketAlignment());
            // 只有 `IsAlignmentDeclared()` 能区分"A2L 未声明"与"声明了 8bit"：
            // 上游对未识别字面量静默保持默认值。
            target.alignment_declared = source.IsAlignmentDeclared();
            for (const auto sub_cmd : source.GetSubCmds()) {
                target.sub_commands.push_back(
                    static_cast<std::uint8_t>(sub_cmd));
            }
            target.transport_version =
                static_cast<std::uint16_t>(source.GetVersion());
        };

        // 顺序约定：`transport` 选中的类别在前（保持 v9 下 endpoint_* 的取值），
        // 另一类别随后；同类内部按 A2L 声明顺序。
        const auto append_udp_endpoints = [&blk, &fill_endpoint, &dto]() {
            for (const auto& udp : blk.GetXcpOnUdpIps()) {
                IfDataXcpEndpointSnapshot endpoint;
                fill_endpoint(endpoint, udp, XcpTransportSnapshot::kUdpIp);
                dto->endpoints.push_back(std::move(endpoint));
            }
        };
        const auto append_tcp_endpoints = [&blk, &fill_endpoint, &dto]() {
            for (const auto& tcp : blk.GetXcpOnTcpIps()) {
                IfDataXcpEndpointSnapshot endpoint;
                fill_endpoint(endpoint, tcp, XcpTransportSnapshot::kTcpIp);
                dto->endpoints.push_back(std::move(endpoint));
            }
        };
        if (dto->transport == XcpTransportSnapshot::kTcpIp) {
            append_tcp_endpoints();
            append_udp_endpoints();
        } else {
            append_udp_endpoints();
            append_tcp_endpoints();
        }

        // 兼容周期：旧 `udp_*` 在存在 UDP 端点时仍填写，内容取**首个 UDP**
        // 端点（v9 时 UDP 与 TCP 不同时存在，故与旧行为一致）。
        for (const auto& endpoint : dto->endpoints) {
            if (endpoint.transport != XcpTransportSnapshot::kUdpIp) {
                continue;
            }
            dto->udp_port = endpoint.port;
            // 旧字段只有一个 host 字符串，按 主机名 → IPv4 → IPv6 回退，
            // 与 v9 的取值口径一致。
            dto->udp_host = endpoint.host_name;
            if (dto->udp_host.empty()) {
                dto->udp_host = endpoint.ipv4_address;
            }
            if (dto->udp_host.empty()) {
                dto->udp_host = endpoint.ipv6_address;
            }
            dto->udp_packet_alignment = endpoint.packet_alignment;
            dto->udp_sub_commands = endpoint.sub_commands;
            break;
        }

        // 旧 `endpoint_*` 一律镜像首个端点（保持 v9 语义，兼容一个周期）。
        if (!dto->endpoints.empty()) {
            const IfDataXcpEndpointSnapshot& first = dto->endpoints.front();
            dto->endpoint_instance_count =
                static_cast<std::uint32_t>(dto->endpoints.size());
            dto->endpoint_port = first.port;
            dto->endpoint_host_name = first.host_name;
            dto->endpoint_ipv4_address = first.ipv4_address;
            dto->endpoint_ipv6_address = first.ipv6_address;
            dto->endpoint_packet_alignment = first.packet_alignment;
            dto->endpoint_alignment_declared = first.alignment_declared;
            dto->endpoint_sub_commands = first.sub_commands;
            dto->endpoint_transport_version = first.transport_version;
        }

        // 端点级版本冗余：无论哪类传输层，都把协议层版本同步一份到端点字段。
        dto->endpoint_protocol_version = dto->protocol_version;
        for (auto& endpoint : dto->endpoints) {
            endpoint.protocol_version = dto->protocol_version;
        }

        if (const auto* dq = cp.GetDaq(); dq != nullptr) {
            // DAQ 能力块 + 事件通道（批次10）
            dto->daq_caps = detail::BuildDaqCaps(*dq);
            for (const auto& ev : dq->GetEventList()) {
                dto->events.push_back(detail::BuildEventSnapshot(ev));
            }
            // 预定义列表快照（仅选定块填充，避免冲突比对时重复追加）
            if (with_daq_lists) {
                for (const auto& list : dq->GetDaqList()) {
                    DaqListSnapshot d;
                    d.number = list.GetNumber();
                    if (const auto& t = list.GetType(); t.has_value()) {
                        switch (*t) {
                            case ::a2l::xcp::DaqListType::DAQ:
                                d.type = DaqListTypeSnapshot::kDaq;
                                break;
                            case ::a2l::xcp::DaqListType::STIM:
                                d.type = DaqListTypeSnapshot::kStim;
                                break;
                            case ::a2l::xcp::DaqListType::DAQ_STIM:
                                d.type = DaqListTypeSnapshot::kDaqStim;
                                break;
                            default:
                                d.type = DaqListTypeSnapshot::kUnknown;
                                break;
                        }
                    }
                    d.max_odt = list.GetMaxOdt();
                    d.max_odt_entries = list.GetMaxOdtEntries();
                    d.first_pid = list.GetFirstPid();
                    d.event_fixed = list.GetEventFixed();
                    d.daq_packed_mode_supported =
                        list.GetDaqPackedModeSupported();
                    for (const auto& odt : list.GetPredefinedList()) {
                        OdtSnapshot o;
                        o.number = odt.number;
                        for (const auto& e : odt.odt_entry_list) {
                            OdtEntrySnapshot ed;
                            ed.number = e.number;
                            ed.address = e.address;
                            ed.address_extension = e.address_extension;
                            ed.size = e.size;
                            ed.bit_offset = e.bit_offset;
                            o.entries.push_back(ed);
                        }
                        d.predefined_odts.push_back(o);
                    }
                    daq_lists_.push_back(std::move(d));
                }
            }
        }
    }

    /** 上游解析器实例（DLL 内拥有，绝不出边界）。 */
    std::unique_ptr<::a2l::A2lFile> file_;
    /** 符号快照（Load 后不可变）。 */
    std::vector<SymbolSnapshot> symbols_;
    /** TYPEDEF_STRUCTURE 元数据快照（批次13，B-12；Load 后不可变）。 */
    std::vector<StructInfoSnapshot> typedef_structs_;
    /** INSTANCE 元数据快照（批次13，B-12；Load 后不可变）。 */
    std::vector<StructInfoSnapshot> instances_;
    /** TYPEDEF_MEASUREMENT 事实快照（Load 后不可变）。 */
    std::vector<TypedefMeasurementSnapshot> typedef_measurements_;
    /** TYPEDEF_CHARACTERISTIC 类型/轴事实快照（Load 后不可变）。 */
    std::vector<TypedefCharacteristicSnapshot> typedef_characteristics_;
    /** MEMORY_SEGMENT 地址范围及 XCP PAGE 静态声明快照。 */
    std::vector<MemorySegmentSnapshot> memory_segments_;
    /** DAQ_LIST 快照。 */
    std::vector<DaqListSnapshot> daq_lists_;
    /** COMPU_METHOD 名 → 转换快照。 */
    std::unordered_map<std::string, ConversionSnapshot> conversions_;
    /** IF_DATA XCP 快照。 */
    IfDataXcpSnapshot if_data_xcp_;
    /** 是否已成功加载。 */
    bool loaded_ = false;
    /**
     * @brief 阶段进度百分比（批次13：解析线程写、调用方线程轮询读）。
     * @details 取值恒为 kProgressStage* 之一（或复位后的 0）；用 atomic 是为了
     *          让"异步解析中轮询 Progress()"这条契约无数据竞争。
     */
    std::atomic<int> progress_ = 0;
    /// @brief 阶段进度：已受理（Load 入口）
    static constexpr int kProgressStageAccepted = 5;
    /// @brief 阶段进度：`/include` 预扫描通过
    static constexpr int kProgressStagePreScan = 25;
    /// @brief 阶段进度：上游 `ParseFile()` 返回
    static constexpr int kProgressStageParsed = 70;
    /// @brief 阶段进度：全部快照构建完成（= 100）
    static constexpr int kProgressStageDone = 100;
    /** 最近错误码。 */
    ErrorCode last_code_ = ErrorCode::Ok;
    /** 最近错误文本。 */
    std::string last_error_;
    /** 最近错误的 A2L 行号（0=无信息；>0 才允许进 Error.line，B-19）。 */
    std::uint32_t last_error_line_ = 0;
    /** 最近错误的 include 链（批次12，B-18；仅预扫描错误非空）。 */
    std::vector<std::string> last_include_chain_;
    /**
     * @brief 被跳过的 include 目标（v12；非 A2L 伴生文件缺失）。
     * @details 上游 `FixIncludeFile()` 对缺失的非 A2L 文件是"跳过并继续"，
     *          本 SDK 在预扫描阶段把它们记下来（UTF-8 全路径），供桥接层
     *          转成 LoadWarning。成功加载后保持可用，ResetState 清空。
     */
    std::vector<std::string> skipped_includes_;
    /** IF_DATA XCP 来源 MODULE（B-17；空=自动选择）。 */
    std::string active_module_;
    /** 是否允许 include 越根（B-18 默认禁止）。 */
    bool allow_include_outside_root_ = false;
    /** 异步解析线程。 */
    std::thread parse_thread_;
    /** 异步任务输入路径。 */
    std::string async_path_;
    /** 异步任务快速模式标志。 */
    bool async_module_only_ = false;
    /** 异步完成回调。 */
    std::function<void(int)> completed_cb_local_;
    /** 阶段进度回调（批次13；仅异步路径持有）。 */
    std::function<void(int)> progress_cb_local_;
};

}  // namespace calmcar::xcp::a2l

#endif  // LIBXCP_A2L_SRC_A2L_LOADER_HPP_
