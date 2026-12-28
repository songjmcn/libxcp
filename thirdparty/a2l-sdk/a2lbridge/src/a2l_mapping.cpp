// =============================================================================
// a2l_mapping.cpp —— 上游 a2l → 内部领域快照的映射层（唯一翻译单元）
//
// 本文件是唯一同时看到上游 a2l 头与内部快照/领域类型的翻译单元：上游类型在
// 此终结为快照；快照 → 公开领域类型的显式映射也在本文件完成（B-3/B-8/B-9）。
// =============================================================================

#include "a2l_mapping.hpp"

#include <algorithm>
#include <optional>
#include <utility>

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

namespace calmcar::xcp::a2l {

namespace detail {

// ----------------------------------------------------------------------------
// 枚举映射（B-3：显式一对一，未列出的上游值一律落 kUnknown，禁止猜默认宽度）
// ----------------------------------------------------------------------------

/** 上游数据类型 → DTO。 */
AsamDataTypeSnapshot MapDataType(::a2l::A2lDataType t) {
    switch (t) {
        case ::a2l::A2lDataType::UBYTE:
            return AsamDataTypeSnapshot::kUByte;
        case ::a2l::A2lDataType::SBYTE:
            return AsamDataTypeSnapshot::kSByte;
        case ::a2l::A2lDataType::UWORD:
            return AsamDataTypeSnapshot::kUWord;
        case ::a2l::A2lDataType::SWORD:
            return AsamDataTypeSnapshot::kSWord;
        case ::a2l::A2lDataType::ULONG:
            return AsamDataTypeSnapshot::kULong;
        case ::a2l::A2lDataType::SLONG:
            return AsamDataTypeSnapshot::kSLong;
        case ::a2l::A2lDataType::A_UINT64:
            return AsamDataTypeSnapshot::kAUint64;
        case ::a2l::A2lDataType::A_INT64:
            return AsamDataTypeSnapshot::kAInt64;
        case ::a2l::A2lDataType::FLOAT16_IEEE:
            return AsamDataTypeSnapshot::kFloat16Ieee;
        case ::a2l::A2lDataType::FLOAT32_IEEE:
            return AsamDataTypeSnapshot::kFloat32Ieee;
        case ::a2l::A2lDataType::FLOAT64_IEEE:
            return AsamDataTypeSnapshot::kFloat64Ieee;
        case ::a2l::A2lDataType::UNKNOWN:
        default:
            return AsamDataTypeSnapshot::kUnknown;
    }
}

/** ASAM 类型 → 单元素字节宽（B-3 显式表；kUnknown → 0 由上层判错）。 */
std::uint8_t TypeWidthBytes(AsamDataTypeSnapshot t) {
    switch (t) {
        case AsamDataTypeSnapshot::kUByte:
        case AsamDataTypeSnapshot::kSByte:
            return 1;
        case AsamDataTypeSnapshot::kUWord:
        case AsamDataTypeSnapshot::kSWord:
        case AsamDataTypeSnapshot::kFloat16Ieee:
            return 2;
        case AsamDataTypeSnapshot::kULong:
        case AsamDataTypeSnapshot::kSLong:
        case AsamDataTypeSnapshot::kFloat32Ieee:
            return 4;
        case AsamDataTypeSnapshot::kAUint64:
        case AsamDataTypeSnapshot::kAInt64:
        case AsamDataTypeSnapshot::kFloat64Ieee:
            return 8;
        case AsamDataTypeSnapshot::kUnknown:
        default:
            return 0;
    }
}

/** CHARACTERISTIC 类型 → DTO。 */
CharacteristicTypeSnapshot MapCharType(::a2l::A2lCharacteristicType t) {
    switch (t) {
        case ::a2l::A2lCharacteristicType::VALUE:
            return CharacteristicTypeSnapshot::kValue;
        case ::a2l::A2lCharacteristicType::CURVE:
            return CharacteristicTypeSnapshot::kCurve;
        case ::a2l::A2lCharacteristicType::MAP:
            return CharacteristicTypeSnapshot::kMap;
        case ::a2l::A2lCharacteristicType::CUBOID:
            return CharacteristicTypeSnapshot::kCuboid;
        case ::a2l::A2lCharacteristicType::CUBE_4:
            return CharacteristicTypeSnapshot::kCube4;
        case ::a2l::A2lCharacteristicType::CUBE_5:
            return CharacteristicTypeSnapshot::kCube5;
        case ::a2l::A2lCharacteristicType::VAL_BLK:
            return CharacteristicTypeSnapshot::kValBlk;
        case ::a2l::A2lCharacteristicType::ASCII:
            return CharacteristicTypeSnapshot::kAscii;
        case ::a2l::A2lCharacteristicType::UNKNOWN:
        default:
            return CharacteristicTypeSnapshot::kNone;
    }
}

/** AXIS_DESCR 类型 → SDK DTO。 */
AxisTypeSnapshot MapAxisType(::a2l::A2lAxisType type) {
    switch (type) {
        case ::a2l::A2lAxisType::CURVE_AXIS:
            return AxisTypeSnapshot::kCurveAxis;
        case ::a2l::A2lAxisType::COM_AXIS:
            return AxisTypeSnapshot::kComAxis;
        case ::a2l::A2lAxisType::FIX_AXIS:
            return AxisTypeSnapshot::kFixAxis;
        case ::a2l::A2lAxisType::RES_AXIS:
            return AxisTypeSnapshot::kResAxis;
        case ::a2l::A2lAxisType::STD_AXIS:
            return AxisTypeSnapshot::kStdAxis;
        case ::a2l::A2lAxisType::UNKNOWN:
        default:
            return AxisTypeSnapshot::kUnknown;
    }
}

/** 字节序 → DTO（混合字内/字间序明确报 kUnknown，不做近似）。 */
ByteOrderSnapshot MapByteOrder(::a2l::A2lByteOrder t) {
    switch (t) {
        case ::a2l::A2lByteOrder::MSB_LAST:
            return ByteOrderSnapshot::kMsbLast;
        case ::a2l::A2lByteOrder::MSB_FIRST:
            return ByteOrderSnapshot::kMsbFirst;
        default:
            return ByteOrderSnapshot::kUnknown;
    }
}

/** 存储顺序 → DTO。 */
ArrayOrderSnapshot MapLayout(::a2l::A2lLayout t) {
    switch (t) {
        case ::a2l::A2lLayout::ROW_DIR:
            return ArrayOrderSnapshot::kRowDir;
        case ::a2l::A2lLayout::COLUMN_DIR:
            return ArrayOrderSnapshot::kColumnDir;
        default:
            return ArrayOrderSnapshot::kUnknown;
    }
}

/** 转换类别 → DTO（FORM 归入 kFormulaUnsupported，B-8 仅文本不执行）。 */
ConversionKindSnapshot MapConversionType(::a2l::A2lConversionType t) {
    switch (t) {
        case ::a2l::A2lConversionType::IDENTICAL:
            return ConversionKindSnapshot::kIdentical;
        case ::a2l::A2lConversionType::LINEAR:
            return ConversionKindSnapshot::kLinear;
        case ::a2l::A2lConversionType::RAT_FUNC:
            return ConversionKindSnapshot::kRatFunc;
        case ::a2l::A2lConversionType::TAB_INTP:
            return ConversionKindSnapshot::kTabIntp;
        case ::a2l::A2lConversionType::TAB_NOINTP:
            return ConversionKindSnapshot::kTabNoIntp;
        case ::a2l::A2lConversionType::TAB_VERB:
            return ConversionKindSnapshot::kTabVerb;
        case ::a2l::A2lConversionType::FORM:
            return ConversionKindSnapshot::kFormulaUnsupported;
        case ::a2l::A2lConversionType::UNKNOWN:
        default:
            return ConversionKindSnapshot::kNone;
    }
}

/** 传输层类型判定（按 XcpDataBlock
 * 中出现的首个传输层块，检查顺序固定保证确定性）。 */
XcpTransportSnapshot PickTransport(const ::a2l::xcp::XcpDataBlock& blk) {
    if (!blk.GetXcpOnCans().empty()) return XcpTransportSnapshot::kCan;
    if (!blk.GetXcpOnFlxs().empty()) return XcpTransportSnapshot::kFlx;
    if (!blk.GetXcpOnUsbs().empty()) return XcpTransportSnapshot::kUsb;
    if (!blk.GetXcpOnSxis().empty()) return XcpTransportSnapshot::kSxi;
    if (!blk.GetXcpOnTcpIps().empty()) return XcpTransportSnapshot::kTcpIp;
    if (!blk.GetXcpOnUdpIps().empty()) return XcpTransportSnapshot::kUdpIp;
    if (!blk.GetXcpOnSimulinks().empty()) return XcpTransportSnapshot::kSimulink;
    return XcpTransportSnapshot::kNone;
}

// ----------------------------------------------------------------------------
// RECORD_LAYOUT 平坦性判定（B-4 最小推导前置，批次10）与类别归一（批次13）
// ----------------------------------------------------------------------------

/**
 * @brief 判断 RECORD_LAYOUT 是否为"纯标量 VALUE 版式"（除 FNC_VALUES
 * 外全默认）。
 *
 * 只要存在任何轴点/距离算子/保留字段/识别字段（哪怕 DataType==UNKNOWN 之外的
 * 残留），即拒绝推导 —— 元素类型必须能被唯一证明（B-4 禁止猜测）。
 * @param rl 上游 RECORD_LAYOUT。
 * @return true = 除 FNC_VALUES 外无任何布局字段。
 */
bool IsPlainValueLayout(const ::a2l::RecordLayout& rl) {
    auto dist_empty = [](const ::a2l::A2lDistOp& d) {
        return d.DataType == ::a2l::A2lDataType::UNKNOWN && d.Position == 0;
    };
    auto axis_empty = [](const ::a2l::A2lAxisPts& a) {
        return a.DataType == ::a2l::A2lDataType::UNKNOWN;
    };
    if (!axis_empty(rl.AxisPtsX()) || !axis_empty(rl.AxisPtsY()) ||
        !axis_empty(rl.AxisPtsZ()) || !axis_empty(rl.AxisPts4()) ||
        !axis_empty(rl.AxisPts5())) {
        return false;
    }
    if (rl.AxisRescaleX().DataType != ::a2l::A2lDataType::UNKNOWN) {
        return false;
    }
    const ::a2l::A2lDistOp* dists[] = {
        &rl.DistOpX(),    &rl.DistOpY(),    &rl.DistOpZ(),    &rl.DistOp4(),
        &rl.DistOp5(),    &rl.NoAxisPtsX(), &rl.NoAxisPtsY(), &rl.NoAxisPtsZ(),
        &rl.NoAxisPts4(), &rl.NoAxisPts5(), &rl.NoRescaleX(), &rl.OffsetX(),
        &rl.OffsetY(),    &rl.OffsetZ(),    &rl.Offset4(),    &rl.Offset5(),
        &rl.RipAddrW(),   &rl.RipAddrX(),   &rl.RipAddrY(),   &rl.RipAddrZ(),
        &rl.RipAddr4(),   &rl.RipAddr5(),   &rl.SrcAddrX(),   &rl.SrcAddrY(),
        &rl.SrcAddrZ(),   &rl.SrcAddr4(),   &rl.SrcAddr5(),   &rl.ShiftOpX(),
        &rl.ShiftOpY(),   &rl.ShiftOpZ(),   &rl.ShiftOp4(),   &rl.ShiftOp5(),
    };
    for (const ::a2l::A2lDistOp* d : dists) {
        if (!dist_empty(*d)) return false;
    }
    if (rl.FixNoAxisPtsX() != 0 || rl.FixNoAxisPtsY() != 0 ||
        rl.FixNoAxisPtsZ() != 0 || rl.FixNoAxisPts4() != 0 ||
        rl.FixNoAxisPts5() != 0) {
        return false;
    }
    if (!rl.ReservedList().empty()) return false;
    if (rl.Identification().DataType != ::a2l::A2lDataType::UNKNOWN) {
        return false;
    }
    return true;
}

/**
 * @brief 判断版式是否含任一 AXIS_PTS_*（仅轴点，不含其它非连续要素）。
 * @param rl 上游 RECORD_LAYOUT。
 * @return true = 至少一个轴点算子被声明。
 */
bool HasAxisPoints(const ::a2l::RecordLayout& rl) {
    const ::a2l::A2lAxisPts* axes[] = {&rl.AxisPtsX(), &rl.AxisPtsY(),
                                     &rl.AxisPtsZ(), &rl.AxisPts4(),
                                     &rl.AxisPts5()};
    for (const ::a2l::A2lAxisPts* a : axes) {
        if (a->DataType != ::a2l::A2lDataType::UNKNOWN) return true;
    }
    return false;
}

/**
 * @brief RECORD_LAYOUT → DTO 类别（批次13，B-4/B-12 判定接线的数据来源）。
 *
 * 判定顺序固定（先证明"纯标量连续"，再区分轴点，其余归复合），
 * 全部基于上游既有 getter，不引入任何新解析（禁止自研预处理）。
 * @param rl 上游 RECORD_LAYOUT（调用方已确保非空）。
 * @return kPlainScalar / kAxisPts / kComplex 三者之一。
 */
RecordLayoutKindSnapshot ClassifyRecordLayout(const ::a2l::RecordLayout& rl) {
    if (IsPlainValueLayout(rl)) return RecordLayoutKindSnapshot::kPlainScalar;
    if (HasAxisPoints(rl)) return RecordLayoutKindSnapshot::kAxisPts;
    return RecordLayoutKindSnapshot::kComplex;
}

// ----------------------------------------------------------------------------
// /include 图预扫描（B-18：循环检测 + 深度≤32 + 根目录约束，批次10）
//
// 上游 A2lScanner::FixIncludeFile() 自身无循环/深度/越根保护（.a2l 递归
// ParseFile 会在自包含场景栈溢出），因此必须在 ParseFile 之前拦截。
// 手段：只剔除注释后行扫 /include 指令（非完整词法）；解析不到/文件缺失
// 的 include 交给上游原样报错，本扫描只拦截"确定存在的"循环/深度/越根。
// ----------------------------------------------------------------------------

/**
 * @brief 把上游 CompuMethod（连同其引用的 COMPU_TAB / UNIT）拍平成
 * ConversionSnapshot。
 * @param cm     上游转换方法（可为空指针 → kind=kNone）。
 * @param module 所属模块（查 COMPU_TAB / UNIT）。
 * @return 转换快照。
 */
ConversionSnapshot BuildConversion(const ::a2l::CompuMethod* cm,
                              const ::a2l::Module& module) {
    ConversionSnapshot out;
    if (cm == nullptr) {
        return out;  // kind 默认 kNone
    }
    out.name = cm->Name();
    out.kind = MapConversionType(cm->Type());
    out.formula = cm->Formula();
    out.status_string_ref = cm->StatusStringRef();

    // 单位：RefUnit 名直接透出（UNIT 对象在 bridge 侧不需要更多结构）
    out.unit = cm->RefUnit();

    // 标准 COEFFS_LINEAR 依次为 factor（C）和 additive offset（O）。
    // 非标准 COEFFS fallback 保留既有 offset/factor
    // 解释；本批不重定义其方言语义。
    if (out.kind == ConversionKindSnapshot::kLinear) {
        const auto& lin = cm->CoeffsLinear();
        const auto& co = cm->Coeffs();
        if (lin.size() >= 2) {
            out.coeffs.c = lin[0];  // 比例 factor
            out.coeffs.o = lin[1];  // 加法偏移
            out.coeffs.f = 0.0;     // 标准 LINEAR 不提供独立 F 项
        } else if (co.size() >= 2) {
            out.coeffs.o = co[0];
            out.coeffs.c = co[1];
            out.coeffs.f = 0.0;
        }
    } else if (out.kind == ConversionKindSnapshot::kRatFunc) {
        // COEFFS N1 N2 N3 D1 D2 D3（上游 grammar 顺序）
        const auto& co = cm->Coeffs();
        if (co.size() >= 6) {
            out.coeffs.n1 = co[0];
            out.coeffs.n2 = co[1];
            out.coeffs.n3 = co[2];
            out.coeffs.d1 = co[3];
            out.coeffs.d2 = co[4];
            out.coeffs.d3 = co[5];
        }
    } else if (out.kind == ConversionKindSnapshot::kTabIntp ||
               out.kind == ConversionKindSnapshot::kTabNoIntp) {
        const ::a2l::CompuTab* tab = module.GetCompuTab(cm->CompuTabRef());
        if (tab != nullptr) {
            for (const auto& [in_val, out_val] : tab->KeyValueList()) {
                ConversionTableEntrySnapshot e;
                e.input_min = in_val;
                e.input_max = in_val;
                e.numeric_output = true;
                e.numeric_value = out_val;
                e.output_text = std::to_string(out_val);
                out.table.push_back(e);
            }
        }
    } else if (out.kind == ConversionKindSnapshot::kTabVerb) {
        const ::a2l::CompuVtab* vtab = module.GetCompuVtab(cm->CompuTabRef());
        if (vtab != nullptr) {
            for (const auto& [in_val, text] : vtab->KeyValueList()) {
                ConversionTableEntrySnapshot e;
                e.input_min = in_val;
                e.input_max = in_val;
                e.numeric_output = false;
                e.output_text = text;
                out.table.push_back(e);
            }
        }
    }
    return out;
}

/**
 * @brief 采集一个 MEASUREMENT 的完整快照。
 * @param m      上游测量对象。
 * @param module 所属模块。
 * @return 符号 DTO。
 */
SymbolSnapshot BuildMeasurementSymbol(const ::a2l::Measurement& m,
                                 const ::a2l::Module& module) {
    SymbolSnapshot s;
    s.module_name = module.Name();
    s.name = m.Name();
    s.description = m.Description();
    s.kind = SymbolKindSnapshot::kMeasurement;
    s.characteristic_type = CharacteristicTypeSnapshot::kNone;
    s.data_type = MapDataType(m.DataType());
    s.element_size_bytes = TypeWidthBytes(s.data_type);
    s.xcp_address = m.EcuAddress();
    s.address_extension =
        static_cast<std::uint8_t>(m.EcuAddressExtension() & 0xFF);
    s.byte_order = MapByteOrder(m.ByteOrder());
    s.array_order = MapLayout(m.Layout());
    s.bit_mask = m.BitMask();
    s.error_mask = m.ErrorMask();
    // B-2 规则连续布局：stride = 前面低维元素数 × 元素宽（批次10 修正；
    // bridge 的 CountElements 以同一递推做二次校验，不规则即整组拒绝）
    std::uint64_t low_extent_product = 1;
    if (m.ArraySize() > 0) {
        DimensionSnapshot d;
        d.extent = m.ArraySize();
        d.byte_stride = s.element_size_bytes;
        s.dimensions.push_back(d);
        low_extent_product *= m.ArraySize();
    }
    for (const auto dim : m.MatrixDim()) {
        DimensionSnapshot d;
        d.extent = dim;
        d.byte_stride = low_extent_product * s.element_size_bytes;
        s.dimensions.push_back(d);
        low_extent_product *= dim;
    }
    // 多维规则性校验交给 bridge（B-1/B-15），SDK 只忠实透传源数据。
    s.read_write = m.ReadWrite();
    if (m.HaveLimit()) {
        s.have_limit = true;
        s.lower_limit = m.LowerLimit();
        s.upper_limit = m.UpperLimit();
    }
    s.phys_unit = m.PhysUnit();
    s.ref_memory_segment = m.RefMemorySegment();
    s.compu_method_name = m.Conversion();
    s.conversion =
        BuildConversion(module.GetCompuMethod(m.Conversion()), module);
    // MEASUREMENT 自身的有效 XCPplus IF_DATA 优先；无效/缺失时回退 plain XCP。
    const ::a2l::xcp::XcpDataBlock* plus = m.GetXcpPlusDataBlock();
    const ::a2l::xcp::XcpDataBlock* plain = m.GetXcpDataBlock();
    const ::a2l::xcp::XcpDataBlock* block = plus != nullptr && plus->IsOk() ? plus
                                          : plain != nullptr && plain->IsOk()
                                              ? plain
                                              : nullptr;
    if (block != nullptr) {
        const ::a2l::xcp::DaqEvent* event =
            block->GetCommonParameters().GetDaqEvent();
        if (event != nullptr) {
            const auto& fixed = event->GetFixedEventList();
            const auto& defaults = event->GetDefaultEventList();
            const auto& available = event->GetAvailableEventList();
            const auto& consistency = event->GetConsistencyEventList();
            s.daq_event_fixed.assign(fixed.begin(), fixed.end());
            s.daq_event_default.assign(defaults.begin(), defaults.end());
            s.daq_event_available.assign(available.begin(), available.end());
            // v11：CONSISTENCY 单列一表（XCP §4.1.5 规定无 DEFAULT 时作默认分配），
            // 不与 default 合并——合并会让"未声明 default"和"声明了同号 default"
            // 两种 A2L 在 DTO 里无法区分。
            s.daq_consistency_event.assign(consistency.begin(),
                                           consistency.end());
        }
    }
    return s;
}

/**
 * @brief 判断 A2L 的 CALIBRATION_ACCESS 是否允许标定写入。
 * @details ASAM MCD-2 MC V1.4 起用 CALIBRATION_ACCESS 取代 READ_ONLY 表达可写性
 *          （规范 §4.7.28：「It substitutes the READ_ONLY attribute」）。
 *          - 未声明（UNKNOWN）或显式 CALIBRATION：沿用 READ_ONLY / READ_WRITE 判据，
 *            因此对本仓现有的 XCPlite 系（V1.2/V2.2 都不输出该关键字）行为不变。
 *          - NO_CALIBRATION：规范要求"不可改、只能读"。
 *          - OFFLINE_CALIBRATION：可刷写但不可在线标定。
 *          - NOT_IN_MCD_SYSTEM：MCD 系统不可读写。
 * @param access 上游枚举值。
 * @return true 表示该声明不额外禁止写入。
 */
[[nodiscard]] bool CalibrationAccessAllowsWrite(
    ::a2l::A2lCalibrationAccess access) {
    switch (access) {
        case ::a2l::A2lCalibrationAccess::NO_CALIBRATION:
        case ::a2l::A2lCalibrationAccess::OFFLINE_CALIBRATION:
        case ::a2l::A2lCalibrationAccess::NOT_IN_MCD_SYSTEM:
            return false;
        case ::a2l::A2lCalibrationAccess::CALIBRATION:
        case ::a2l::A2lCalibrationAccess::UNKNOWN:
        default:
            return true;
    }
}

/**
 * @brief 采集一个 CHARACTERISTIC 的完整快照。
 * @param c      上游特性对象。
 * @param module 所属模块。
 * @return 符号 DTO。
 */
SymbolSnapshot BuildCharacteristicSymbol(const ::a2l::Characteristic& c,
                                    const ::a2l::Module& module) {
    SymbolSnapshot s;
    s.module_name = module.Name();
    s.name = c.Name();
    s.description = c.Description();
    s.kind = SymbolKindSnapshot::kCharacteristic;
    s.characteristic_type = MapCharType(c.Type());
    // B-4 最小推导（批次10 建立、批次13 放宽）：RECORD_LAYOUT 必须是
    // "纯标量连续版式"（除单段 FNC_VALUES 外全默认、FNC_VALUES 起始位置为 0、
    // ADDRESS_TYPE=DIRECT）才能由 FNC_VALUES 的 DATA_TYPE 证明**元素类型**；
    // 在此之上：
    //   * VALUE      → 标量，维度表保持空；
    //   * VAL_BLK    → 元素数**必须**由 MATRIX_DIM 乘积证明（批次13 T13-09），
    //                  不可证（无 MATRIX_DIM / 含 0 / 乘积溢出）即保持
    //                  kUnknown，由桥接层按 B-3 拒绝；可证时写单维 extent
    //                  （批次13 T13-10 的 B-1/B-2 寻址通路）。
    //   * ASCII 以及 CURVE/MAP/复合版式 → 一律保持 kUnknown：ASCII 的字节数
    //     在上游不可证（MAX_LENGTH 无词法/语法、Characteristic 无长度 getter，
    //     批次13 核证 T13-02），禁止臆造长度。
    s.data_type = AsamDataTypeSnapshot::kUnknown;
    s.element_size_bytes = 0;
    s.record_layout_name = c.Deposit();
    s.record_layout_kind = RecordLayoutKindSnapshot::kNotProvided;
    if (const ::a2l::RecordLayout* rl = module.GetRecordLayout(c.Deposit());
        rl != nullptr) {
        s.record_layout_kind = ClassifyRecordLayout(*rl);
        const ::a2l::A2lFncValue& fnc = rl->FncValues();
        // FNC_VALUES 起始位置口径（XCPlite 对手端协议调试核证）：
        //   * ASAP2/CANape 生态按 1 起始书写（`FNC_VALUES 1 UBYTE …`，
        //     值从记录第 1 槽 = 元素偏移 0 开始）；
        //   * 本项目 golden 语料按 0 起始书写（`FNC_VALUES 0 …`，同语义）。
        // 两者都表示"值占据记录开头、无前置槽位"，元素类型因此可唯一证明；
        // Position > 1（0 基 > 0）存在未知前置槽位，维持不可证拒绝。
        const bool fnc_at_record_start = fnc.Position == 0 || fnc.Position == 1;
        const bool provable_element =
            fnc.DataType != ::a2l::A2lDataType::UNKNOWN && fnc_at_record_start &&
            fnc.AddressType == ::a2l::A2lAddressType::DIRECT &&
            s.record_layout_kind == RecordLayoutKindSnapshot::kPlainScalar;
        if (provable_element &&
            (c.Type() == ::a2l::A2lCharacteristicType::VALUE ||
             c.Type() == ::a2l::A2lCharacteristicType::VAL_BLK)) {
            s.data_type = MapDataType(fnc.DataType);
            s.element_size_bytes = TypeWidthBytes(s.data_type);
            if (c.Type() == ::a2l::A2lCharacteristicType::VAL_BLK) {
                // 连续 VAL_BLK：元素数 = MATRIX_DIM 各维乘积（单维 extent）；
                // 低维递推与溢出防护沿用批次10 口径
                std::uint64_t extent = 1;
                bool countable = !c.MatrixDim().empty();
                for (const auto dim : c.MatrixDim()) {
                    if (dim == 0 || extent > UINT64_MAX / dim) {
                        countable = false;
                        break;
                    }
                    extent *= dim;
                }
                if (countable && s.element_size_bytes != 0) {
                    DimensionSnapshot d;
                    d.extent = extent;
                    d.byte_stride = s.element_size_bytes;
                    s.dimensions.push_back(d);
                } else {
                    // 元素数不可证 → 整体退回未知类型（不半证半猜）
                    s.data_type = AsamDataTypeSnapshot::kUnknown;
                    s.element_size_bytes = 0;
                }
            }
        }
    }
    s.xcp_address = c.Address();
    s.address_extension =
        static_cast<std::uint8_t>(c.EcuAddressExtension() & 0xFF);
    s.byte_order = MapByteOrder(c.ByteOrder());
    s.bit_mask = c.BitMask();
    // 可写性 = 原有 READ_ONLY 判据 且 CALIBRATION_ACCESS 未额外禁止（方案 A）。
    // XCPlite 系生成器不输出 CALIBRATION_ACCESS，此处取 UNKNOWN 分支，行为不变。
    s.read_write =
        !c.ReadOnly() && CalibrationAccessAllowsWrite(c.CalibrationAccess());
    if (c.HaveLimit()) {
        s.have_limit = true;
        s.lower_limit = c.LowerLimit();
        s.upper_limit = c.UpperLimit();
    }
    s.phys_unit = c.PhysUnit();
    s.ref_memory_segment = c.RefMemorySegment();
    s.compu_method_name = c.Conversion();
    s.conversion =
        BuildConversion(module.GetCompuMethod(c.Conversion()), module);
    // v11：CHARACTERISTIC 此前**完全不导出** DAQ_EVENT（本函数直接 return），
    // 于是任何带 IF_DATA XCP DAQ_EVENT 的 CHARACTERISTIC 在 DTO 里都显示
    // "未声明事件"。这里按 MEASUREMENT 的同一口径补齐四张表（有效 XCPplus
    // IF_DATA 优先、无效/缺失回退 plain XCP）。行为中性：CHARACTERISTIC 能否
    // 进入 DAQ 由上层策略决定（symbol_policy.hpp 只接受 MEASUREMENT）。
    {
        const ::a2l::xcp::XcpDataBlock* plus = c.GetXcpPlusDataBlock();
        const ::a2l::xcp::XcpDataBlock* plain = c.GetXcpDataBlock();
        const ::a2l::xcp::XcpDataBlock* block =
            plus != nullptr && plus->IsOk() ? plus
            : plain != nullptr && plain->IsOk() ? plain
                                                : nullptr;
        if (block != nullptr) {
            if (const auto* event =
                    block->GetCommonParameters().GetDaqEvent()) {
                const auto& fixed = event->GetFixedEventList();
                const auto& defaults = event->GetDefaultEventList();
                const auto& available = event->GetAvailableEventList();
                const auto& consistency = event->GetConsistencyEventList();
                s.daq_event_fixed.assign(fixed.begin(), fixed.end());
                s.daq_event_default.assign(defaults.begin(), defaults.end());
                s.daq_event_available.assign(available.begin(),
                                             available.end());
                s.daq_consistency_event.assign(consistency.begin(),
                                               consistency.end());
            }
        }
    }
    return s;
}

// ----------------------------------------------------------------------------
// TYPEDEF_STRUCTURE / INSTANCE 采集（批次13，B-12：只识别、不展开）
// ----------------------------------------------------------------------------

/**
 * @brief 采集一个 TYPEDEF_STRUCTURE 的元数据快照。
 * @param st     上游结构体定义。
 * @param module 所属模块。
 * @return 元数据 DTO（成员只存名/偏移/引用 TYPEDEF 名，**不递归展开**）。
 */
StructInfoSnapshot BuildStructureInfo(const ::a2l::Structure& st,
                                 const ::a2l::Module& module) {
    StructInfoSnapshot d;
    d.name = st.Name();
    d.description = st.Description();
    d.module_name = module.Name();
    d.is_instance = false;
    d.size_bytes = st.Size();  // TYPEDEF_STRUCTURE 的 SIZE 定位参数原值
    d.address = 0;             // 类型本身无 ECU 地址
    d.address_type = static_cast<std::uint8_t>(st.AddressType());
    d.layout = 0;          // Structure 无 Layout getter（不可证 → 0）
    d.read_write = false;  // 类型定义不谈读写（INSTANCE 才有 READ_WRITE）
    // 成员：上游为 unordered_map，按名升序发射以固定快照顺序（B-20 确定性）
    std::vector<const ::a2l::A2lStructureComponent*> members;
    members.reserve(st.StructureComponents().size());
    for (const auto& [member_name, component] : st.StructureComponents()) {
        if (component) {
            members.push_back(component.get());
        }
    }
    std::sort(
        members.begin(), members.end(),
        [](const ::a2l::A2lStructureComponent* a,
           const ::a2l::A2lStructureComponent* b) { return a->Name < b->Name; });
    for (const ::a2l::A2lStructureComponent* c : members) {
        StructMemberSnapshot m;
        m.name = c->Name;
        m.typedef_name = c->Typedef;  // 引用名；不解析其类型链（B-12 首版边界）
        m.address_offset = c->AddressOffset;
        m.address_type = static_cast<std::uint8_t>(c->AddressType);
        m.layout = static_cast<std::uint8_t>(c->Layout);
        m.matrix_dim.assign(c->MatrixDim.begin(), c->MatrixDim.end());
        d.members.push_back(std::move(m));
    }
    return d;
}

/**
 * @brief 采集一个 INSTANCE 的元数据快照。
 * @param in     上游实例对象。
 * @param module 所属模块。
 * @return 元数据 DTO。
 */
StructInfoSnapshot BuildInstanceInfo(const ::a2l::Instance& in,
                                const ::a2l::Module& module) {
    StructInfoSnapshot d;
    d.name = in.Name();
    d.description = in.Description();
    d.module_name = module.Name();
    d.is_instance = true;
    d.ref_typedef = in.RefTypeDef();
    d.size_bytes = 0;          // Instance 无 Size()：字节数不可证（禁止猜）
    d.address = in.Address();  // ECU_ADDRESS 定位参数原值（B-1 口径）
    // 批次15（F5）：扩展地址同样原值直传。int64_t → uint8_t 只取低 8 位，
    // 与 XCP 的 EXT 字节宽度一致；上游若给出超 1 字节的值说明 A2L 写错了，
    // 这里不放大也不报错（保持"原值口径"，越界由 XCP 侧命令编码阶段拒绝）
    d.address_extension =
        static_cast<std::uint8_t>(in.EcuAddressExtension() & 0xFF);
    d.ref_memory_segment = in.RefMemorySegment();
    d.address_type = static_cast<std::uint8_t>(in.AddressType());
    d.layout = static_cast<std::uint8_t>(in.Layout());
    // 可写性 = 原有 READ_WRITE 判据 且 CALIBRATION_ACCESS 未额外禁止（方案 A）。
    // INSTANCE 在 ASAP2 里用 CALIBRATION_ACCESS 表达「能否标定」，
    // 规范 §4.7.28：NO_CALIBRATION 只能读、OFFLINE_CALIBRATION 不可在线标定。
    d.read_write =
        in.ReadWrite() && CalibrationAccessAllowsWrite(in.CalibrationAccess());
    // 批次18（16-B）：INSTANCE 的 MATRIX_DIM 原值直传（上游实例属性规则
    // 显式接收：src/a2lparser.y:871）。丢失它会让结构体数组实例只剩第 0 个
    // 元素可寻址；逐元素展开与越界门归桥接层 StructureLayoutResolver。
    d.matrix_dim.assign(in.MatrixDim().begin(), in.MatrixDim().end());
    // 与普通 MEASUREMENT 一致：从有效的 XCPplus/plain XCP IF_DATA 逐表透传
    // DAQ 事件；四表各自独立，绝不互相顶替（DEFAULT 不得冒充固定事件）。
    const ::a2l::xcp::XcpDataBlock* plus = in.GetXcpPlusDataBlock();
    const ::a2l::xcp::XcpDataBlock* plain = in.GetXcpDataBlock();
    const ::a2l::xcp::XcpDataBlock* block = plus != nullptr && plus->IsOk() ? plus
                                          : plain != nullptr && plain->IsOk()
                                              ? plain
                                              : nullptr;
    if (block != nullptr) {
        if (const auto* event = block->GetCommonParameters().GetDaqEvent()) {
            const auto& fixed = event->GetFixedEventList();
            d.daq_event_fixed.assign(fixed.begin(), fixed.end());
            // v11：INSTANCE 与 MEASUREMENT 同口径暴露四张表。结构体实例本身
            // 不参与 DAQ 准入，但它的叶子要继承这些表（结构体形态的 A2L 把
            // DAQ_EVENT 声明在 INSTANCE 上），缺表会让叶子退化成"没有任何
            // 可用事件分配"。
            const auto& defaults = event->GetDefaultEventList();
            d.daq_event_default.assign(defaults.begin(), defaults.end());
            const auto& available = event->GetAvailableEventList();
            d.daq_event_available.assign(available.begin(), available.end());
            const auto& consistency = event->GetConsistencyEventList();
            d.daq_consistency_event.assign(consistency.begin(),
                                           consistency.end());
        }
    }
    return d;
}

/**
 * @brief 采集一个 TYPEDEF_MEASUREMENT 的事实快照（批次18，STRUCTLEAF 16-A）。
 * @param m      上游 typedef 测量对象。
 * @param module 所属模块。
 * @return 事实 DTO（类型经 MapDataType 同口径；换算只存引用名，
 *         解析归消费方经 GetConversion）。
 */
TypedefMeasurementSnapshot BuildTypedefMeasurementSnapshot(const ::a2l::Measurement& m,
                                                 const ::a2l::Module& module) {
    TypedefMeasurementSnapshot d;
    d.name = m.Name();
    d.description = m.Description();
    d.module_name = module.Name();
    d.data_type = MapDataType(m.DataType());
    // B-3：未知类型宽度必为 0（禁止猜），桥接层按宽度门拒绝
    d.element_size_bytes = TypeWidthBytes(d.data_type);
    d.compu_method_name = m.Conversion();
    // 换算快照内嵌（与 BuildMeasurementSymbol 同一口径：NO_COMPU_METHOD /
    // 查不到的引用由 BuildConversion(nullptr) 归一为 kNone，行为一致）
    d.conversion =
        BuildConversion(module.GetCompuMethod(m.Conversion()), module);
    d.phys_unit = m.PhysUnit();
    d.byte_order = MapByteOrder(m.ByteOrder());
    d.matrix_dim.assign(m.MatrixDim().begin(), m.MatrixDim().end());
    d.resolution = m.Resolution();
    d.accuracy = m.Accuracy();
    d.have_limit = m.HaveLimit();
    d.lower_limit = m.LowerLimit();
    d.upper_limit = m.UpperLimit();
    d.bit_mask = m.BitMask();
    d.address_type = static_cast<std::uint8_t>(m.AddressType());
    d.layout = static_cast<std::uint8_t>(m.Layout());
    d.read_write = m.ReadWrite();
    return d;
}

/**
 * @brief 采集 TYPEDEF_CHARACTERISTIC 类型、版式与轴的原始事实。
 * @param c 上游 typedef characteristic。
 * @param module 所属 MODULE。
 * @return 事实 DTO；类型宽度仅由可证明的 FNC_VALUES RECORD_LAYOUT 导出。
 */
TypedefCharacteristicSnapshot BuildTypedefCharacteristicSnapshot(
    const ::a2l::Characteristic& c, const ::a2l::Module& module) {
    TypedefCharacteristicSnapshot d;
    d.name = c.Name();
    d.description = c.Description();
    d.module_name = module.Name();
    d.characteristic_type = MapCharType(c.Type());
    d.data_type = AsamDataTypeSnapshot::kUnknown;
    d.record_layout_name = c.Deposit();
    d.record_layout_kind = RecordLayoutKindSnapshot::kNotProvided;
    if (const ::a2l::RecordLayout* rl = module.GetRecordLayout(c.Deposit());
        rl != nullptr) {
        d.record_layout_kind = ClassifyRecordLayout(*rl);
        const ::a2l::A2lFncValue& fnc = rl->FncValues();
        const bool fnc_at_record_start = fnc.Position == 0 || fnc.Position == 1;
        if ((c.Type() == ::a2l::A2lCharacteristicType::VALUE ||
             c.Type() == ::a2l::A2lCharacteristicType::CURVE) &&
            fnc.DataType != ::a2l::A2lDataType::UNKNOWN && fnc_at_record_start &&
            fnc.AddressType == ::a2l::A2lAddressType::DIRECT &&
            d.record_layout_kind == RecordLayoutKindSnapshot::kPlainScalar) {
            d.data_type = MapDataType(fnc.DataType);
            d.element_size_bytes = TypeWidthBytes(d.data_type);
        }
    }
    d.compu_method_name = c.Conversion();
    d.conversion =
        BuildConversion(module.GetCompuMethod(c.Conversion()), module);
    d.phys_unit = c.PhysUnit();
    d.byte_order = MapByteOrder(c.ByteOrder());
    d.matrix_dim.assign(c.MatrixDim().begin(), c.MatrixDim().end());
    d.have_limit = c.HaveLimit();
    d.lower_limit = c.LowerLimit();
    d.upper_limit = c.UpperLimit();
    d.bit_mask = c.BitMask();

    for (const auto& axis_ptr : c.AxisDescriptions()) {
        TypedefAxisDescrSnapshot axis_dto;
        if (axis_ptr != nullptr) {
            const ::a2l::AxisDescr& axis = *axis_ptr;
            axis_dto.axis_type = MapAxisType(axis.AxisType());
            axis_dto.input_quantity = axis.InputQuantity();
            axis_dto.compu_method_name = axis.Conversion();
            axis_dto.conversion = BuildConversion(
                module.GetCompuMethod(axis.Conversion()), module);
            axis_dto.phys_unit = axis.PhysUnit();
            axis_dto.max_axis_points = axis.MaxAxisPoints();
            axis_dto.lower_limit = axis.LowerLimit();
            axis_dto.upper_limit = axis.UpperLimit();
            axis_dto.axis_pts_ref = axis.AxisPtsRef();
            axis_dto.curve_axis_ref = axis.CurveAxisRef();
            axis_dto.deposit = static_cast<std::uint8_t>(axis.Deposit());
            const ::a2l::A2lFixAxisParDist& fixed_dist = axis.FixAxisParDist();
            axis_dto.has_fix_axis_par_dist = fixed_dist.NoAxisPoints != 0;
            axis_dto.fix_axis_offset = fixed_dist.Offset;
            axis_dto.fix_axis_distance = fixed_dist.Distance;
            axis_dto.fix_axis_points = fixed_dist.NoAxisPoints;
            axis_dto.fixed_axis_values.assign(axis.FixAxisParList().begin(),
                                              axis.FixAxisParList().end());
        }
        d.axis_descriptions.push_back(std::move(axis_dto));
    }
    return d;
}

// ----------------------------------------------------------------------------
// IF_DATA XCP 提取辅助（批次10：能力块/事件通道/§6.3-A 冲突比对）
// ----------------------------------------------------------------------------

/**
 * @brief 上游 DAQ 能力块 → DaqCapsSnapshot（枚举存原始码，bridge 负责语义映射）。
 * @param dq 上游 DAQ 公共参数块。
 * @return 能力快照。
 */
DaqCapsSnapshot BuildDaqCaps(const ::a2l::xcp::Daq& dq) {
    DaqCapsSnapshot c;
    c.type = static_cast<std::uint8_t>(dq.GetType());
    c.max_daq = dq.GetMaxDaq();
    c.max_event_channel = dq.GetMaxEvent();
    c.min_daq = dq.GetMinDaq();
    c.optimisation = static_cast<std::uint8_t>(dq.GetOptimisationType());
    c.address_extension_mode =
        static_cast<std::uint8_t>(dq.GetAddressExtension());
    c.identification_field_type =
        static_cast<std::uint8_t>(dq.GetIdentificationFieldType());
    c.granularity =
        static_cast<std::uint8_t>(dq.GetGranularityOdtEntrySizeDaq());
    c.max_odt_entry_size = dq.GetMaxOdtEntrySize();
    c.overload_indicator = static_cast<std::uint8_t>(dq.GetOverloadIndicator());
    c.prescaler_supported = dq.GetPrescalerSupported();
    c.resume_supported = dq.GetResumeSupported();
    c.store_daq_supported = dq.GetStoreDaqSupported();
    c.dto_ctr_supported = dq.GetDtoCtrSupported();
    c.pid_off_supported = dq.GetPidOffSupported();
    c.odt_strict = dq.GetOptimisationTypeOdtStrict();
    if (const auto* ts = dq.GetTimestamp(); ts != nullptr) {
        using SS = ::a2l::xcp::TimestampSize;
        switch (ts->GetSize()) {
            case SS::SIZE_BYTE:
                c.timestamp_size_bits = 8;
                break;
            case SS::SIZE_WORD:
                c.timestamp_size_bits = 16;
                break;
            case SS::SIZE_DWORD:
                c.timestamp_size_bits = 32;
                break;
            case SS::NO_TIMESTAMP:
            default:
                break;  // 未声明 → nullopt
        }
    }
    return c;
}

/**
 * @brief 上游 EVENT 通道 → EventChannelSnapshot（时间字段为原始码，见 DTO 注释）。
 * @param ev 上游事件通道。
 * @return 事件快照。
 */
EventChannelSnapshot BuildEventSnapshot(const ::a2l::xcp::Event& ev) {
    EventChannelSnapshot e;
    e.name = ev.GetName();
    e.short_name = ev.GetShortName();
    e.number = ev.GetNumber();
    e.type =
        static_cast<std::uint8_t>(ev.GetType());  // 1=DAQ 2=STIM 3=DAQ_STIM
    e.max_daq_list = ev.GetMaxDaqList();
    e.time_cycle = ev.GetTimeCycle();
    e.time_unit = ev.GetTimeUnit();
    e.priority = ev.GetPriority();
    if (const auto& cons = ev.GetConsistency(); cons.has_value()) {
        e.consistency = static_cast<std::uint8_t>(*cons);
    }
    return e;
}

/**
 * @brief 在模块内按 §6.3-A 定位有效 XCP 块（只看 IsOk 的块）。
 *
 * 两遍搜索保证"XCPplus 在任何位置都优先于 plain XCP"：
 * 位置优先级 = 模块级（A2lObject 基类）> MEMORY_SEGMENT > MEMORY_LAYOUT。
 * @param m 上游模块。@param want_plus true=只找 XCPplus，false=只找 plain XCP。
 * @return 有效块；无则 nullptr。
 */
const ::a2l::xcp::XcpDataBlock* FindXcpBlock(const ::a2l::Module& m,
                                           bool want_plus) {
    const auto pick = [](const ::a2l::xcp::XcpDataBlock* b) {
        return (b != nullptr && b->IsOk()) ? b : nullptr;
    };
    if (want_plus) {
        if (const auto* b = pick(m.GetXcpPlusDataBlock())) return b;
        for (const auto& seg : m.ModPar().MemorySegmentList) {
            if (const auto* b = pick(seg.GetXcpPlusDataBlock())) return b;
        }
        for (const auto& lay : m.ModPar().MemoryLayoutList) {
            if (const auto* b = pick(lay.GetXcpPlusDataBlock())) return b;
        }
    } else {
        if (const auto* b = pick(m.GetXcpDataBlock())) return b;
        for (const auto& seg : m.ModPar().MemorySegmentList) {
            if (const auto* b = pick(seg.GetXcpDataBlock())) return b;
        }
        for (const auto& lay : m.ModPar().MemoryLayoutList) {
            if (const auto* b = pick(lay.GetXcpDataBlock())) return b;
        }
    }
    return nullptr;
}

/**
 * @brief 显式映射上游XCP PAGE写权限枚举。
 * @param access 上游A2L解析结果。
 * @return 对应DTO枚举；未知值保守返回kUnknown。
 */
XcpPageWriteAccessSnapshot MapPageWriteAccess(
    ::a2l::xcp::WriteAccessType access) noexcept {
    switch (access) {
        case ::a2l::xcp::WriteAccessType::XCP_WRITE_ACCESS_NOT_ALLOWED:
            return XcpPageWriteAccessSnapshot::kNotAllowed;
        case ::a2l::xcp::WriteAccessType::XCP_WRITE_ACCESS_WITHOUT_ECU_ONLY:
            return XcpPageWriteAccessSnapshot::kWithoutEcuOnly;
        case ::a2l::xcp::WriteAccessType::XCP_WRITE_ACCESS_WITH_ECU_ONLY:
            return XcpPageWriteAccessSnapshot::kWithEcuOnly;
        case ::a2l::xcp::WriteAccessType::XCP_WRITE_ACCESS_DONT_CARE:
            return XcpPageWriteAccessSnapshot::kDontCare;
    }
    return XcpPageWriteAccessSnapshot::kUnknown;
}

/**
 * @brief 导出 MEMORY_SEGMENT 地址范围及其可解析的 XCP SEGMENT/PAGE 声明。
 * @param segment 上游 MEMORY_SEGMENT。
 * @param module 所属 MODULE。
 * @return 不推导缺失的 XCP 信息；无效子块只保留地址范围。
 */
MemorySegmentSnapshot BuildMemorySegmentSnapshot(const ::a2l::A2lMemorySegment& segment,
                                       const ::a2l::Module& module) {
    MemorySegmentSnapshot dto;
    dto.name = segment.Name;
    dto.description = segment.Description;
    dto.module_name = module.Name();
    dto.address = segment.Address;
    dto.size = segment.Size;

    const ::a2l::xcp::XcpDataBlock* block = segment.GetXcpDataBlock();
    if (block == nullptr || !block->IsOk()) {
        return dto;
    }
    const ::a2l::xcp::Segment* xcp_segment =
        block->GetCommonParameters().GetSegment();
    if (xcp_segment == nullptr) {
        return dto;
    }

    dto.has_xcp_segment = true;
    dto.segment_number = xcp_segment->GetNumber();
    dto.number_of_pages = xcp_segment->GetNumberOfPages();
    dto.address_extension = xcp_segment->GetAddressExtension();
    dto.pages.reserve(xcp_segment->GetPages().size());
    for (const ::a2l::xcp::Page& page : xcp_segment->GetPages()) {
        MemoryPageSnapshot page_dto;
        page_dto.number = page.GetNumber();
        page_dto.ecu_access_type =
            static_cast<std::uint8_t>(page.GetEcuAccessType());
        page_dto.xcp_read_access_type =
            static_cast<std::uint8_t>(page.GetReadAccessType());
        page_dto.xcp_write_access_type =
            MapPageWriteAccess(page.GetWriteAccessType());
        page_dto.init_segment = page.GetInitSegment();
        dto.pages.push_back(std::move(page_dto));
    }
    return dto;
}

/** @brief 追加一条 XCP vs XCPplus 参数差异（值相同则不记录）。 */
void AppendConflict(const char* param, const std::string& plain_value,
                    const std::string& plus_value,
                    std::vector<XcpPlusConflictSnapshot>* out) {
    if (plain_value == plus_value) {
        return;
    }
    out->push_back(XcpPlusConflictSnapshot{param, plain_value, plus_value});
}

/**
 * @brief §6.3-A：同参数两块取值差异比对（标量/端点字段 + 子命令列表文本化，
 *        Info 级）。
 * @param plain plain XCP 块快照。@param plus XCPplus 块快照（以它为准）。
 * @param out 差异列表输出。
 */
void DiffIfData(const IfDataXcpSnapshot& plain, const IfDataXcpSnapshot& plus,
                std::vector<XcpPlusConflictSnapshot>* out) {
    const auto bo_name = [](ByteOrderSnapshot b) -> std::string {
        switch (b) {
            case ByteOrderSnapshot::kMsbLast:
                return "MSB_LAST";
            case ByteOrderSnapshot::kMsbFirst:
                return "MSB_FIRST";
            default:
                return "UNKNOWN";
        }
    };
    AppendConflict("PROTOCOL_VERSION", std::to_string(plain.protocol_version),
                   std::to_string(plus.protocol_version), out);
    AppendConflict("MAX_CTO", std::to_string(plain.max_cto),
                   std::to_string(plus.max_cto), out);
    AppendConflict("MAX_DTO", std::to_string(plain.max_dto),
                   std::to_string(plus.max_dto), out);
    AppendConflict("BYTE_ORDER", bo_name(plain.byte_order),
                   bo_name(plus.byte_order), out);
    AppendConflict("ADDRESS_GRANULARITY",
                   std::to_string(plain.address_granularity),
                   std::to_string(plus.address_granularity), out);
    AppendConflict("TRANSPORT",
                   std::to_string(static_cast<int>(plain.transport)),
                   std::to_string(static_cast<int>(plus.transport)), out);
    // v9（批次 B-T4）：端点比对改用 `endpoint_*`。
    // 此前这里只比对 `udp_*`，而 SDK 从未给 TCP 端点填过那四个字段，于是
    // **TCP 端点的端口/主机/对齐/子命令差异一律漏报**（两侧都是空值，
    // AppendConflict 判定"无差异"）。改用统一的 `endpoint_*` 后，UDP 与 TCP
    // 的端点差异都能被发现。
    // 标签：PORT/HOST 由 UDP 专属改为 ENDPOINT 通用（这两项此前无测试断言，
    // 改名不影响既有契约）；PACKET_ALIGNMENT/SUB_CMDS 本就是传输层中性的
    // 名称，保持不变。
    AppendConflict("ENDPOINT_PORT", std::to_string(plain.endpoint_port),
                   std::to_string(plus.endpoint_port), out);
    AppendConflict("ENDPOINT_HOST", plain.endpoint_host_name,
                   plus.endpoint_host_name, out);
    // 批次12（§6.3-A）：端点新增两项纳入同参数差异比对。文本按位宽呈现
    // （8/16/32），原始码 0/1/2 不直接示人；越界码显示 UNKNOWN。
    //
    // 契约（历史遗漏项 L-B2 起）：数值差异由 `PACKET_ALIGNMENT` 一行承担；
    // **数值相同时**，若两侧"是否显式声明 PACKET_ALIGNMENT"不一致，再单独追加
    // 一行 `PACKET_ALIGNMENT_DECLARED`。后者的取值是"已声明 / 未声明"，不是
    // 伪造成某个位宽——XCP 侧未声明表示"ECU 没给对齐证据"，XCPplus 侧显式 8 bit
    // 表示"明确要求 8 bit"，两者数值相同但证据强度不同，漏报会让消费方误判。
    // 之所以只在同值时报：值不同时数值行已足以说明差异，再报一行属于噪声。
    const auto align_name = [](std::uint8_t raw) -> std::string {
        return raw <= 2 ? std::to_string(8u << raw) : std::string("UNKNOWN");
    };
    AppendConflict("PACKET_ALIGNMENT", align_name(plain.endpoint_packet_alignment),
                   align_name(plus.endpoint_packet_alignment), out);
    // 声明状态只在数值相同（即数值行不会触发）时才单独成行：见上方契约。
    if (plain.endpoint_packet_alignment == plus.endpoint_packet_alignment &&
        plain.endpoint_alignment_declared !=
            plus.endpoint_alignment_declared) {
        const auto declared_name = [](bool declared) -> std::string {
            return declared ? std::string("已声明") : std::string("未声明");
        };
        AppendConflict("PACKET_ALIGNMENT_DECLARED",
                       declared_name(plain.endpoint_alignment_declared),
                       declared_name(plus.endpoint_alignment_declared), out);
    }
    const auto subcmd_name = [](const std::vector<std::uint8_t>& cmds) {
        std::string s;
        for (const std::uint8_t c : cmds) {
            if (!s.empty()) {
                s += ",";
            }
            s += std::to_string(c);
        }
        return s;
    };
    AppendConflict("SUB_CMDS", subcmd_name(plain.endpoint_sub_commands),
                   subcmd_name(plus.endpoint_sub_commands), out);
    AppendConflict("SEED_AND_KEY", plain.seed_and_key_function,
                   plus.seed_and_key_function, out);
}


}  // namespace detail

namespace detail {

Error MapSdkError(ErrorCode code, Phase fallback_phase,
                  std::string_view message) {
    Error e;
    e.phase = fallback_phase;
    e.severity = Severity::Error;
    e.message = std::string(message);
    // 装载器已直接产出领域错误码；这里只补"阶段"与历史口径（B-19）。
    switch (code) {
        case ErrorCode::Ok:
            e.code = ErrorCode::Internal;  // Ok 出现在错误路径只能是内部矛盾
            break;
        case ErrorCode::NotReady:
            e.code = ErrorCode::NotReady;
            e.phase = Phase::Runtime;
            break;
        case ErrorCode::NotFound:
            e.code = ErrorCode::NotFound;
            break;
        case ErrorCode::AmbiguousName:
            e.code = ErrorCode::AmbiguousName;
            break;
        case ErrorCode::UnsupportedAddressingMode:
            e.code = ErrorCode::UnsupportedAddressingMode;
            e.phase = Phase::Address;
            break;
        case ErrorCode::AddressOverflow:
            e.code = ErrorCode::AddressOverflow;
            e.phase = Phase::Address;
            break;
        case ErrorCode::UnsupportedDataType:
            e.code = ErrorCode::UnsupportedDataType;
            break;
        case ErrorCode::InvalidLayout:
            e.code = ErrorCode::InvalidLayout;
            e.phase = Phase::Layout;
            break;
        case ErrorCode::ConversionNotInvertible:
            e.code = ErrorCode::ConversionNotInvertible;
            e.phase = Phase::Conversion;
            break;
        case ErrorCode::UnsupportedConversion:
            e.code = ErrorCode::UnsupportedConversion;
            e.phase = Phase::Conversion;
            break;
        case ErrorCode::RawSizeMismatch:
            e.code = ErrorCode::RawSizeMismatch;
            e.phase = Phase::Conversion;
            break;
        case ErrorCode::BadArgument:
            e.code = ErrorCode::BadArgument;
            break;
        case ErrorCode::ParseFailed:
            e.code = ErrorCode::ParseFailed;
            e.phase = Phase::Load;
            break;
        case ErrorCode::IoError:
            e.code = ErrorCode::IoError;
            e.phase = Phase::Load;
            break;
        case ErrorCode::Internal:
            e.code = ErrorCode::Internal;
            break;
        default:
            e.code = ErrorCode::Internal;
            break;
    }
    return e;
}

ByteOrder ConvertByteOrder(ByteOrderSnapshot dto) noexcept {
    return dto == ByteOrderSnapshot::kMsbFirst ? ByteOrder::MsbFirst
                                                  : ByteOrder::MsbLast;
}

std::string MakeQualifiedKey(std::string_view module_name,
                             std::string_view symbol_name) {
    std::string key;
    key.reserve(module_name.size() + 2 + symbol_name.size());
    key.append(module_name);
    key += "::";
    key.append(symbol_name);
    return key;
}

AsamDataType ConvertDataType(AsamDataTypeSnapshot dto) noexcept {
    using S = AsamDataTypeSnapshot;
    using D = AsamDataType;
    switch (dto) {
        case S::kUByte:
            return D::UByte;
        case S::kSByte:
            return D::SByte;
        case S::kUWord:
            return D::UWord;
        case S::kSWord:
            return D::SWord;
        case S::kULong:
            return D::ULong;
        case S::kSLong:
            return D::SLong;
        case S::kAUint64:
            return D::ULong64;
        case S::kAInt64:
            return D::SLong64;
        case S::kFloat16Ieee:
            return D::Float16;
        case S::kFloat32Ieee:
            return D::Float32;
        case S::kFloat64Ieee:
            return D::Float64;
        case S::kUnknown:
        default:
            // Boolean/BitText/String 等在 SDK 层已归并为 kUnknown；
            // bridge 一律按 UnsupportedDataType 处理，禁止猜宽度（B-3）
            return D::Unknown;
    }
}

CharacteristicType ConvertCharType(CharacteristicTypeSnapshot dto) noexcept {
    using S = CharacteristicTypeSnapshot;
    using D = CharacteristicType;
    switch (dto) {
        case S::kNone:
            return D::None;
        case S::kValue:
            return D::Value;
        case S::kCurve:
            return D::Curve;
        case S::kMap:
            return D::Map;
        case S::kCuboid:
            return D::Cuboid;
        case S::kCube4:
            return D::Cube4;
        case S::kCube5:
            return D::Cube5;
        case S::kValBlk:
            return D::ValBlk;
        case S::kAscii:
            return D::Ascii;
        default:
            return D::None;
    }
}

ConversionInfo ConvertConversion(const ConversionSnapshot& dto) {
    ConversionInfo info;
    info.compu_method_name = dto.name;
    info.unit = dto.unit;
    switch (dto.kind) {
        case ConversionKindSnapshot::kIdentical:
            info.kind = ConversionKind::Identical;
            break;
        case ConversionKindSnapshot::kLinear: {
            info.kind = ConversionKind::Linear;
            LinearCoefficients c;
            c.c = dto.coeffs.c;
            c.o = dto.coeffs.o;
            c.f = dto.coeffs.f;
            info.payload = c;
            break;
        }
        case ConversionKindSnapshot::kRatFunc: {
            info.kind = ConversionKind::RatFunc;
            RatFuncCoefficients r;
            r.n1 = dto.coeffs.n1;
            r.n2 = dto.coeffs.n2;
            r.n3 = dto.coeffs.n3;
            r.d1 = dto.coeffs.d1;
            r.d2 = dto.coeffs.d2;
            r.d3 = dto.coeffs.d3;
            info.payload = r;
            break;
        }
        case ConversionKindSnapshot::kTabIntp:
        case ConversionKindSnapshot::kTabNoIntp:
        case ConversionKindSnapshot::kTabVerb: {
            info.kind = dto.kind == ConversionKindSnapshot::kTabIntp
                            ? ConversionKind::TabIntp
                        : dto.kind == ConversionKindSnapshot::kTabNoIntp
                            ? ConversionKind::TabNoIntp
                            : ConversionKind::TabVerb;
            std::vector<ConversionTableEntry> table;
            table.reserve(dto.table.size());
            for (const ConversionTableEntrySnapshot& row : dto.table) {
                ConversionTableEntry entry;
                entry.input_min = row.input_min;
                entry.input_max = row.input_max;
                entry.numeric_output = row.numeric_output;
                if (row.numeric_output) {
                    entry.output = row.numeric_value;
                } else {
                    entry.output = row.output_text;
                }
                table.push_back(std::move(entry));
            }
            info.payload = std::move(table);
            break;
        }
        case ConversionKindSnapshot::kFormulaUnsupported:
            // FORM：仅保留原文（B-8），payload 为公式文本
            info.kind = ConversionKind::FormulaUnsupported;
            info.payload = dto.formula;
            break;
        case ConversionKindSnapshot::kNone:
        default:
            info.kind = ConversionKind::None;
            break;
    }
    return info;
}

SymbolInfo ConvertSymbol(const SymbolSnapshot& dto) {
    SymbolInfo info;
    info.module_name = dto.module_name;
    info.name = dto.name;
    info.description = dto.description;
    switch (dto.kind) {
        case SymbolKindSnapshot::kMeasurement:
            info.kind = SymbolKind::Measurement;
            break;
        case SymbolKindSnapshot::kCharacteristic:
            info.kind = SymbolKind::Characteristic;
            break;
        case SymbolKindSnapshot::kStructure:
            info.kind = SymbolKind::Structure;
            break;
        default:
            info.kind = SymbolKind::Measurement;
            break;
    }
    info.characteristic_type = ConvertCharType(dto.characteristic_type);
    info.data_type = ConvertDataType(dto.data_type);
    // B-1：ECU_ADDRESS 原值直传，绝不乘 AG；extension 独立字段
    info.xcp_address = dto.xcp_address;
    info.address_extension = dto.address_extension;
    // B-3：元素宽以显式类型映射为准（SDK 与 bridge 双保险，不一致时以
    // 类型映射为准并拒绝——未知类型 element_size 必为 0）
    const std::uint8_t mapped = ElementSizeOf(info.data_type);
    info.element_size_bytes = mapped;
    info.dimensions.reserve(dto.dimensions.size());
    for (const DimensionSnapshot& d : dto.dimensions) {
        Dimension dim;
        dim.source_lower_bound = d.source_lower_bound;
        dim.extent = d.extent;
        dim.byte_stride = d.byte_stride;
        info.dimensions.push_back(dim);
    }
    info.array_order = dto.array_order == ArrayOrderSnapshot::kColumnDir
                           ? ArrayOrder::ColumnMajor
                           : ArrayOrder::RowMajor;
    info.byte_order = ConvertByteOrder(dto.byte_order);
    if (dto.daq_bit_offset.has_value()) {
        info.daq_bit_offset = dto.daq_bit_offset;  // B-9：与 bit_mask 分离
    }
    info.bit_mask = dto.bit_mask;
    if (dto.error_mask.has_value()) {
        info.error_mask = dto.error_mask;  // 仅保存，不推导 valid（B-9）
    }
    info.read_write = dto.read_write;
    info.conversion = ConvertConversion(dto.conversion);
    // B-10 单位归一（批次10）：PHYS_UNIT 原文优先，为空时才保留
    // COMPU_METHOD 的 REF_UNIT 作为回退
    if (!dto.phys_unit.empty()) {
        info.conversion.unit = dto.phys_unit;
    }
    info.ref_memory_segment = dto.ref_memory_segment;
    if (dto.have_limit) {
        info.have_limit = true;
        info.lower_limit = dto.lower_limit;
        info.upper_limit = dto.upper_limit;
    }
    info.daq_event_fixed = dto.daq_event_fixed;
    info.daq_event_default = dto.daq_event_default;
    info.daq_event_available = dto.daq_event_available;
    // v11：CONSISTENCY 单列透传（语义见 a2l_types.hpp 该字段注释）。
    info.daq_consistency_event = dto.daq_consistency_event;
    return info;
}

SymbolInfo ConvertStructure(const StructInfoSnapshot& dto) {
    SymbolInfo info;
    info.module_name = dto.module_name;
    info.name = dto.name;
    // B-12 首版边界：STRUCTURE/INSTANCE 只做"可识别的元数据"。成员清单不在
    // SymbolInfo 里展开（无 leaf 通路），但成员数/引用 TYPEDEF 名/读写声明
    // 是快照里可证的 fact，写进 description 供 UI 展示与用例断言。
    std::string derived;
    if (dto.is_instance) {
        derived = "[INSTANCE ref_typedef=" + dto.ref_typedef +
                  " read_write=" + (dto.read_write ? "1" : "0") + "]";
    } else {
        derived =
            "[TYPEDEF_STRUCTURE members=" + std::to_string(dto.members.size()) +
            " size_bytes=" + std::to_string(dto.size_bytes) + "]";
    }
    info.description =
        dto.description.empty() ? derived : dto.description + " " + derived;
    info.kind = SymbolKind::Structure;
    info.characteristic_type = CharacteristicType::None;
    // 未知类型 → element_size 必为 0（B-3 禁止猜宽度），STRUCTURE 因此
    // 天然无法参与字节数计算与换算；门面另有显式 UnsupportedOperation 门。
    info.data_type = AsamDataType::Unknown;
    info.element_size_bytes = 0;
    info.dimensions.clear();  // 成员不展开为维度（禁止扁平化猜测）
    // INSTANCE 的 ECU_ADDRESS 原值直传（B-1：绝不乘 AG）；TYPEDEF 无地址=0
    info.xcp_address = dto.address;
    // 批次15（F5）：INSTANCE 的 ECU_ADDRESS_EXTENSION 原值直传（此前恒 0，
    // 会让分段地址上的实例静默指错内存）。TYPEDEF 无地址，该值本就是 0。
    info.address_extension = dto.address_extension;
    info.read_write = false;  // B-12：结构体读写一律拒绝，不随声明放行
    return info;
}

SymbolInfo ConvertTypedefCharacteristic(
    const TypedefCharacteristicSnapshot& dto) {
    SymbolInfo info;
    info.module_name = dto.module_name;
    info.name = dto.name;
    info.description = dto.description;
    info.kind = SymbolKind::Characteristic;
    info.characteristic_type = ConvertCharType(dto.characteristic_type);
    info.data_type = ConvertDataType(dto.data_type);
    info.element_size_bytes = ElementSizeOf(info.data_type);
    info.byte_order = ConvertByteOrder(dto.byte_order);
    info.conversion = ConvertConversion(dto.conversion);
    if (!dto.phys_unit.empty()) {
        info.conversion.unit = dto.phys_unit;
    }
    if (dto.have_limit) {
        info.have_limit = true;
        info.lower_limit = dto.lower_limit;
        info.upper_limit = dto.upper_limit;
    }
    // TYPEDEF自身没有实例地址和实例READ_WRITE；调用方必须从INSTANCE继承。
    info.read_write = false;
    return info;
}

MemorySegmentInfo ConvertMemorySegment(const MemorySegmentSnapshot& dto) {
    MemorySegmentInfo info;
    info.module_name = dto.module_name;
    info.name = dto.name;
    info.address = dto.address;
    info.size = dto.size;
    info.address_extension = dto.address_extension;
    info.segment_number = dto.segment_number;
    info.page_count = dto.number_of_pages;
    info.has_xcp_segment = dto.has_xcp_segment;
    info.pages.reserve(dto.pages.size());
    for (const MemoryPageSnapshot& page : dto.pages) {
        MemoryPageInfo converted;
        converted.number = page.number;
        converted.ecu_access = page.ecu_access_type;
        converted.xcp_read_access = page.xcp_read_access_type;
        switch (page.xcp_write_access_type) {
            case XcpPageWriteAccessSnapshot::kNotAllowed:
                converted.xcp_write_access = XcpPageWriteAccess::NotAllowed;
                break;
            case XcpPageWriteAccessSnapshot::kWithoutEcuOnly:
                converted.xcp_write_access = XcpPageWriteAccess::WithoutEcuOnly;
                break;
            case XcpPageWriteAccessSnapshot::kWithEcuOnly:
                converted.xcp_write_access = XcpPageWriteAccess::WithEcuOnly;
                break;
            case XcpPageWriteAccessSnapshot::kDontCare:
                converted.xcp_write_access = XcpPageWriteAccess::DontCare;
                break;
            case XcpPageWriteAccessSnapshot::kUnknown:
            default:
                converted.xcp_write_access = XcpPageWriteAccess::Unknown;
                break;
        }
        info.pages.push_back(converted);
    }
    return info;
}

bool ConvertRecordLayoutInfo(const SymbolSnapshot& dto,
                             RecordLayoutInfo* out) {
    if (out == nullptr) {
        return false;
    }
    using S = RecordLayoutKindSnapshot;
    if (dto.record_layout_kind == S::kNotProvided) {
        // 无版式信息（无 DEPOSIT 或模块内查不到 RECORD_LAYOUT）：
        // 不据此判定"不可执行"，交由 B-3 元素宽度门处理
        return false;
    }
    out->name = dto.record_layout_name;
    switch (dto.record_layout_kind) {
        case S::kPlainScalar:
            // 纯标量 FNC_VALUES 连续版式（VALUE 与连续 VAL_BLK 共用）
            out->kind = RecordLayoutKind::FncValues;
            out->writable = true;
            return true;
        case S::kAxisPts:
            out->kind = RecordLayoutKind::AxisPts;
            out->writable = false;
            return true;
        case S::kComplex:
            out->kind = RecordLayoutKind::Complex;
            out->writable = false;
            return true;
        case S::kNotProvided:
        default:
            // 未列出的上游取值不猜类别（B-3 同款纪律）
            return false;
    }
}

void ConvertIfDataXcp(const IfDataXcpSnapshot& dto, ProtocolLayerInfo* layer,
                      std::vector<TransportEndpoint>* transports) noexcept {
    if (layer != nullptr) {
        // protocol_version 是 uint16 major<<8|minor，直接取解析结果。
        // 历史上此处曾硬编码 0x0100，导致任何 A2L 都被报成 V1.0：上游
        // liba2l 已正确解析 PROTOCOL_LAYER/VERSION（语法层
        // xcpdataparser.y -> ProtocolLayer::GetVersion -> IfDataXcpSnapshot），
        // 桥接层丢弃该值属于实现错误（V-04）。
        // A2L 未标注该字段时 dto.protocol_version 为 0：保持 0 即可，
        // 0x0000 会被 XcpProtocolVersion::IsValid() 判为「无证据」，
        // 而不是伪造出一个 V1.0。
        layer->version = dto.protocol_version;
        layer->max_cto = dto.max_cto;
        layer->max_dto = dto.max_dto;
        layer->byte_order = ConvertByteOrder(dto.byte_order);
        // address_granularity：0 = A2L 未标注 → 保持默认 Byte（§6.3-A 保守值）
        switch (dto.address_granularity) {
            case 2:
                layer->address_granularity = AddressGranularity::Word;
                break;
            case 4:
                layer->address_granularity = AddressGranularity::Dword;
                break;
            case 1:
            default:
                layer->address_granularity = AddressGranularity::Byte;
                break;
        }
        // 批次10（§6.1 数据补全）：t1..t7、可选命令码、Seed&Key、ECU 状态
        for (std::size_t i = 0; i < 7; ++i) {
            layer->timeout_ms[i] = dto.timers[i];
        }
        layer->optional_commands = dto.optional_commands;
        layer->seed_and_key_function = dto.seed_and_key_function;
        layer->has_ecu_states = dto.has_ecu_states;
    }
    if (transports != nullptr &&
        dto.transport != XcpTransportSnapshot::kNone) {
        TransportEndpoint ep;
        switch (dto.transport) {
            case XcpTransportSnapshot::kCan:
                ep.kind = TransportEndpoint::Kind::Can;
                break;
            case XcpTransportSnapshot::kFlx:
                ep.kind = TransportEndpoint::Kind::Flx;
                break;
            case XcpTransportSnapshot::kUsb:
                ep.kind = TransportEndpoint::Kind::Usb;
                break;
            case XcpTransportSnapshot::kSxi:
                ep.kind = TransportEndpoint::Kind::Sxi;
                break;
            case XcpTransportSnapshot::kTcpIp:
                ep.kind = TransportEndpoint::Kind::TcpIp;
                break;
            case XcpTransportSnapshot::kUdpIp:
                ep.kind = TransportEndpoint::Kind::UdpIp;
                break;
            default:
                ep.kind = TransportEndpoint::Kind::UdpIp;
                break;
        }
        // v10（历史遗漏项 L-C）：端点事实以 `endpoints` 列表为准，逐个展开；
        // 列表为空时回退到 v9 的摊平字段，保证旧版 SDK 仍可用。
        //
        // 每个端点自带 `transport` 类别，因此同一份 A2L 里 UDP 与 TCP 端点可以
        // 同时出现在 `transports` 里（v9 只发布 `dto.transport` 选中的那一类）。
        //
        // 取值优先级：HOST_NAME 优先，回退 ADDRESS，再回退 IPV6
        // （Vector 工具链事实约定：运行时生成器常只写 `ADDRESS "IP"`，
        //  此时 HOST_NAME 为空，必须回退，否则端点主机恒空）。
        const auto fill_endpoint = [](TransportEndpoint& ep,
                                      const IfDataXcpEndpointSnapshot& src,
                                      std::uint32_t instance_count) {
            ep.remote_host = src.host_name;
            if (ep.remote_host.empty()) {
                ep.remote_host = src.ipv4_address;
            }
            if (ep.remote_host.empty()) {
                ep.remote_host = src.ipv6_address;
            }
            ep.remote_port = src.port;
            // Transport Layer 版本（不是 PROTOCOL_LAYER 的版本）：
            // 0 仍表示「A2L 未声明该段版本」。
            ep.version = src.transport_version;
            // alignment / 子命令对 XCPonTCP/IP 与 XCPonUDP/IP 均有意义
            // （规范 ASAM AE MCD-1 XCP on Ethernet 两类传输层都定义
            //  PACKET_ALIGNMENT 与 OPTIONAL_TL_SUBCMD）。CAN/FLX/USB/SXI
            // 不取这两个字段，保持默认值，不臆造。
            if (ep.kind == TransportEndpoint::Kind::UdpIp ||
                ep.kind == TransportEndpoint::Kind::TcpIp) {
                // 上游原码 0/1/2 = 8/16/32 bit；>2 判为未知 → 0（防御分支，
                // 上游枚举实际只会给 0/1/2）。
                ep.packet_alignment =
                    src.packet_alignment <= 2
                        ? static_cast<std::uint8_t>(8u << src.packet_alignment)
                        : 0;
                // alignment 声明位：false 表示 A2L 未写 PACKET_ALIGNMENT，
                // 此时上面的 packet_alignment 只是 AML 默认值（8 bit），
                // **不构成** ECU 实际对齐的事实，消费方不得据此推断 Profile。
                ep.packet_alignment_declared = src.alignment_declared;
                ep.sub_commands = src.sub_commands;
                ep.instance_count = instance_count;
            }
        };

        // 端点类别到桥接层 Kind 的映射（不含 kNone）。
        const auto kind_of = [](XcpTransportSnapshot transport)
            -> std::optional<TransportEndpoint::Kind> {
            switch (transport) {
                case XcpTransportSnapshot::kCan:
                    return TransportEndpoint::Kind::Can;
                case XcpTransportSnapshot::kFlx:
                    return TransportEndpoint::Kind::Flx;
                case XcpTransportSnapshot::kUsb:
                    return TransportEndpoint::Kind::Usb;
                case XcpTransportSnapshot::kSxi:
                    return TransportEndpoint::Kind::Sxi;
                case XcpTransportSnapshot::kTcpIp:
                    return TransportEndpoint::Kind::TcpIp;
                case XcpTransportSnapshot::kUdpIp:
                    return TransportEndpoint::Kind::UdpIp;
                default:
                    return std::nullopt;
            }
        };

        if (!dto.endpoints.empty()) {
            // 每个端点报"同类共有几个"，消费方据此判定是否存在多实例歧义。
            for (const auto& source : dto.endpoints) {
                const auto kind = kind_of(source.transport);
                if (!kind.has_value()) {
                    continue;  // 未知类别不臆造
                }
                const auto instance_count = static_cast<std::uint32_t>(
                    std::count_if(dto.endpoints.begin(), dto.endpoints.end(),
                                  [&source](const auto& other) {
                                      return other.transport == source.transport;
                                  }));
                TransportEndpoint mapped;
                mapped.kind = *kind;
                fill_endpoint(mapped, source, instance_count);
                transports->push_back(std::move(mapped));
            }
        } else {
            // 兼容路径（v9 数据形态）：只有摊平字段可用。
            ep.remote_host = dto.endpoint_host_name;
            if (ep.remote_host.empty()) {
                ep.remote_host = dto.endpoint_ipv4_address;
            }
            if (ep.remote_host.empty()) {
                ep.remote_host = dto.endpoint_ipv6_address;
            }
            ep.remote_port = dto.endpoint_port;
            ep.version = dto.endpoint_transport_version;
            if (ep.kind == TransportEndpoint::Kind::UdpIp ||
                ep.kind == TransportEndpoint::Kind::TcpIp) {
                ep.packet_alignment =
                    dto.endpoint_packet_alignment <= 2
                        ? static_cast<std::uint8_t>(
                              8u << dto.endpoint_packet_alignment)
                        : 0;
                ep.packet_alignment_declared = dto.endpoint_alignment_declared;
                ep.sub_commands = dto.endpoint_sub_commands;
                ep.instance_count = dto.endpoint_instance_count;
            }
            transports->push_back(std::move(ep));
        }
    }
}

DaqListLayout ConvertDaqList(const DaqListSnapshot& dto) {
    DaqListLayout layout;
    layout.number = dto.number;
    layout.event_fixed = dto.event_fixed;  // 事件通道反查用（批次10）
    // 批次15（F1）：A2L 声明的 FIRST_PID 必须透传。此前它被丢弃，解码只能落回
    // "PID == 列表号"，而列表号与其它列表的 PID 同属一个编号空间，撞上时会用
    // 错列表的布局且**毫无报错**（docs L2225：绝对 ODT 号 = FIRST_PID + 相对
    // ODT 号）。是否据此生成 PID 路由见 A2lBridge::CreateDaqLayout。
    layout.first_pid = dto.first_pid;
    layout.odts.reserve(dto.predefined_odts.size());
    for (const OdtSnapshot& odt : dto.predefined_odts) {
        OdtLayout o;
        o.number = odt.number;
        o.entries.reserve(odt.entries.size());
        for (const OdtEntrySnapshot& entry : odt.entries) {
            OdtEntryLayout e;
            e.number = entry.number;
            e.address = entry.address;  // B-1：原值直传
            e.address_extension = entry.address_extension;
            e.size_bytes = entry.size;
            e.bit_offset = entry.bit_offset;  // B-9
            // symbol_name 由 bridge 反查地址表填充（禁止猜测，查不到留空）
            o.entries.push_back(std::move(e));
        }
        layout.odts.push_back(std::move(o));
    }
    return layout;
}

DaqInfo ConvertDaqCaps(const DaqCapsSnapshot& dto) {
    DaqInfo d;
    // type：0=STATIC 1=DYNAMIC（原始码显式映射，禁止序号推断）
    d.static_supported = (dto.type == 0);
    d.dynamic_supported = (dto.type == 1);
    d.max_daq = dto.max_daq;
    d.max_event_channel = dto.max_event_channel;
    d.min_daq = dto.min_daq;
    d.odt_entry_min_size_bytes = dto.granularity;  // 1/2/4/8 字节粒度
    d.max_odt_entry_size = dto.max_odt_entry_size;
    // OPTIMISATION_TYPE：0..5 → Default..MaxEntrySize（顺序显式写出）
    switch (dto.optimisation) {
        case 1:
            d.odt_type = DaqInfo::OdtType::Odt16;
            break;
        case 2:
            d.odt_type = DaqInfo::OdtType::Odt32;
            break;
        case 3:
            d.odt_type = DaqInfo::OdtType::Odt64;
            break;
        case 4:
            d.odt_type = DaqInfo::OdtType::Alignment;
            break;
        case 5:
            d.odt_type = DaqInfo::OdtType::MaxEntrySize;
            break;
        case 0:
        default:
            d.odt_type = DaqInfo::OdtType::Default;
            break;
    }
    // ADDRESS_EXTENSION：上游原始码 0=FREE 1=ODT 3=DAQ（3≠枚举序号！）
    switch (dto.address_extension_mode) {
        case 1:
            d.address_extension_mode = DaqInfo::AddrExtMode::PerOdt;
            break;
        case 3:
            d.address_extension_mode = DaqInfo::AddrExtMode::PerDaq;
            break;
        case 0:
        default:
            d.address_extension_mode = DaqInfo::AddrExtMode::Free;
            break;
    }
    // IDENTIFICATION_FIELD_TYPE：0..3 与领域枚举一一对应
    switch (dto.identification_field_type) {
        case 1:
            d.identification_field_type = DaqInfo::IdFieldType::RelativeByte;
            break;
        case 2:
            d.identification_field_type = DaqInfo::IdFieldType::RelativeWord;
            break;
        case 3:
            d.identification_field_type =
                DaqInfo::IdFieldType::RelativeWordAligned;
            break;
        case 0:
        default:
            d.identification_field_type = DaqInfo::IdFieldType::Absolute;
            break;
    }
    d.dto_counter_supported = dto.dto_ctr_supported;
    d.pid_off_supported = dto.pid_off_supported;
    d.prescaler_supported = dto.prescaler_supported;
    d.resume_supported = dto.resume_supported;
    d.overflow_flag_supported = (dto.overload_indicator != 0);  // ≠NONE
    d.timestamp_max_size_bits = dto.timestamp_size_bits;
    return d;
}

EventChannelInfo ConvertEventSnapshot(const EventChannelSnapshot& dto) {
    EventChannelInfo ev;
    ev.name = dto.name;
    ev.short_name = dto.short_name;
    ev.channel_number = dto.number;
    ev.type = dto.type;
    ev.max_daq_list = dto.max_daq_list;
    ev.time_cycle = dto.time_cycle;
    ev.time_unit = dto.time_unit;
    ev.priority = dto.priority;
    if (dto.consistency.has_value()) {
        ev.consistency = dto.consistency;
        ev.has_consistency = true;
    }
    // cycle_time_us 与 daq_list_numbers 不在此转换：
    // 前者缺 TIME_UNIT 码表（见 EventChannelInfo 类注释），
    // 后者由 BuildIfDataXcp 用 DAQ_LIST 的 EVENT_FIXED 反查回填。
    return ev;
}

}  // namespace detail
}  // namespace calmcar::xcp::a2l
