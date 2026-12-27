// =============================================================================
// a2l_mapping.hpp —— 上游 a2l → 内部领域快照的映射层（内部头，仅 src/ 使用）
//
// 单一映射层：快照结构体 + 上游构建器（a2l_mapping.cpp）+ 快照 → 公开领域类型
// 的显式转换。全部内部使用；不再跨 DLL 边界传 DTO，也没有 ABI 版本税。
// =============================================================================

#ifndef LIBXCP_A2L_SRC_A2L_MAPPING_HPP_
#define LIBXCP_A2L_SRC_A2L_MAPPING_HPP_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "libxcp/a2l/a2l_result.hpp"
#include "libxcp/a2l/a2l_types.hpp"
#include "libxcp/a2l/daq_layout.hpp"
#include "libxcp/a2l/ia2l_database.hpp"
#include "libxcp/a2l/if_data_xcp.hpp"
#include "libxcp/a2l/record_layout.hpp"

#include "a2l/a2lfile.h"
#include "a2l/a2lproject.h"
#include "a2l/a2lstructs.h"
#include "a2l/characteristic.h"
#include "a2l/compumethod.h"
#include "a2l/instance.h"
#include "a2l/measurement.h"
#include "a2l/module.h"
#include "a2l/structure.h"
#include "a2l/xcp/daq.h"
#include "a2l/xcp/event.h"
#include "a2l/xcp/xcpdatablock.h"

namespace calmcar::xcp::a2l {

enum class SymbolKindSnapshot : std::int32_t {
    kMeasurement = 0,     ///< MEASUREMENT
    kCharacteristic = 1,  ///< CHARACTERISTIC
    kStructure = 2,       ///< TYPEDEF_STRUCTURE（仅识别，不支持读写）
};

/** CHARACTERISTIC 的类型关键字。 */
enum class CharacteristicTypeSnapshot : std::int32_t {
    kNone = 0,    ///< MEASUREMENT（无 CHARACTERISTIC 类型）
    kValue = 1,   ///< VALUE
    kCurve = 2,   ///< CURVE
    kMap = 3,     ///< MAP
    kCuboid = 4,  ///< CUBOID
    kCube4 = 5,   ///< CUBE_4
    kCube5 = 6,   ///< CUBE_5
    kValBlk = 7,  ///< VAL_BLK
    kAscii = 8,   ///< ASCII
};

/** TYPEDEF_CHARACTERISTIC 轴描述类型。 */
enum class AxisTypeSnapshot : std::int32_t {
    kCurveAxis = 0,  ///< CURVE_AXIS
    kComAxis = 1,    ///< COM_AXIS
    kFixAxis = 2,    ///< FIX_AXIS
    kResAxis = 3,    ///< RES_AXIS
    kStdAxis = 4,    ///< STD_AXIS
    kUnknown = 5,    ///< 未知或缺失
};

/** ASAM 基本数据类型（A2lDataType 的显式宽度映射，B-3）。 */
enum class AsamDataTypeSnapshot : std::int32_t {
    kUnknown = 0,       ///< 未标注或不支持（禁止猜默认宽度）
    kUByte = 1,         ///< UBYTE  (1 字节)
    kSByte = 2,         ///< SBYTE  (1 字节)
    kUWord = 3,         ///< UWORD  (2 字节)
    kSWord = 4,         ///< SWORD  (2 字节)
    kULong = 5,         ///< ULONG  (4 字节)
    kSLong = 6,         ///< SLONG  (4 字节)
    kAUint64 = 7,       ///< A_UINT64 (8 字节)
    kAInt64 = 8,        ///< A_INT64  (8 字节)
    kFloat16Ieee = 9,   ///< FLOAT16_IEEE (2 字节)
    kFloat32Ieee = 10,  ///< FLOAT32_IEEE (4 字节)
    kFloat64Ieee = 11,  ///< FLOAT64_IEEE (8 字节)
};

/** 字节序（MOD_COMMON BYTE_ORDER）。 */
enum class ByteOrderSnapshot : std::int32_t {
    kUnknown =
        0,  ///< MSB_FIRST_MSW_LAST / MSB_LAST_MSW_FIRST 等混合序 → 明确报不支持
    kMsbLast = 1,   ///< INTEL（小端）
    kMsbFirst = 2,  ///< MOTOROLA（大端）
};

/** 多轴数组存储顺序（MEASUREMENT/CHARACTERISTIC 的 ARRAY_ORDER）。 */
enum class ArrayOrderSnapshot : std::int32_t {
    kUnknown = 0,    ///< 未标注
    kRowDir = 1,     ///< ROW_DIR：第一维变化最快
    kColumnDir = 2,  ///< COLUMN_DIR：最后一维变化最快
};

/** COMPU_METHOD 的转换类别。 */
enum class ConversionKindSnapshot : std::int32_t {
    kIdentical = 0,  ///< IDENTICAL：物理值 == 原始值
    kLinear = 1,     ///< LINEAR：p = f + i*C + O
    kRatFunc = 2,  ///< RAT_FUNC：p = (N1*i^2 + N2*i + N3)/(D1*i^2 + D2*i + D3)
    kTabIntp = 3,  ///< TAB_INTP：查表线性插值
    kTabNoIntp = 4,           ///< TAB_NOINTP：查表取阶梯
    kTabVerb = 5,             ///< TAB_VERB：文本表
    kFormulaUnsupported = 6,  ///< FORM：公式仅文本，不做数值转换（B-8）
    kNone = 7,                ///< 无 COMPU_METHOD
};

/** IF_DATA XCP 传输层标识。 */
enum class XcpTransportSnapshot : std::int32_t {
    kNone = 0,      ///< 未声明具体传输层
    kCan = 1,       ///< XCPonCAN
    kFlx = 2,       ///< XCPonFLX
    kUsb = 3,       ///< XCPonUSB
    kSxi = 4,       ///< XCPonSPI/SCI（SXIP）
    kTcpIp = 5,     ///< XCPonTCP/IP
    kUdpIp = 6,     ///< XCPonUDP/IP
    kSimulink = 7,  ///< XCPonSIMULINK
};

/** DAQ 列表类型（IF_DATA XCP DAQ_LIST TYPE）。 */
enum class DaqListTypeSnapshot : std::int32_t {
    kUnknown = 0,
    kDaq = 1,      ///< DAQ（采集）
    kStim = 2,     ///< STIM（激励）
    kDaqStim = 3,  ///< DAQ_STIM
};

/**
 * @brief RECORD_LAYOUT 的归一化类别（批次13，B-4/B-12）。
 * @details 判定完全来自上游 `RecordLayout` 的既有 getter（不引入新解析）：
 *          除单段 `FNC_VALUES`（Position==0 且 ADDRESS_TYPE==DIRECT）外
 *          全部布局字段均为默认的版式记为 kPlainScalar；含任一
 *          AXIS_PTS_* 记为 kAxisPts；含 RESERVE/DIST_OP/SHIFT_OP/RIP_ADDR/
 *          IDENTIFICATION/AXIS_RESCALE/FIX_NO_AXIS_PTS 等非连续要素记为
 *          kComplex；DEPOSIT 未给出或模块内查不到该 RECORD_LAYOUT 记为
 *          kNotProvided（**表示"无版式信息"，不等于"版式不可执行"**，
 *          桥接层此时不得调用可执行性判定器，仍由 B-3 元素宽度门拒绝）。
 */
enum class RecordLayoutKindSnapshot : std::int32_t {
    kNotProvided = 0,  ///< 无 DEPOSIT 名 / 模块内查不到版式
    kPlainScalar = 1,  ///< 纯标量 FNC_VALUES 连续版式（可执行）
    kAxisPts = 2,      ///< 含 AXIS_PTS_*（仅元数据）
    kComplex = 3,      ///< 含非连续要素（拒绝扁平化猜测）
};

// ----------------------------------------------------------------------------
/**
 * @brief 数组维度信息（B-1/B-15）。
 *
 * extent 为该维元素个数；source_lower_bound 保留 A2L 中显式给出的下界（若有）。
 * 批次11 事实：上游 a2llib 词法+语法均无 ARRAY_DIMENSION/SOURCE_LOWER_BOUNDS
 * （grep 0 命中）→ 该字段恒 0，且含此属性的 A2L 会在上游直接 ParseFailed；
 * 规则 2D 以 MATRIX_DIM 表达（B-2 注记，§6.3 缺口表）。
 * 规则：只要任一维度的 stride 不等于"前面低维乘积 ×
 * 元素大小"，即视为不规则布局， bridge
 * 必须整体拒绝（kInvalidLayout），禁止展平猜测。
 */
struct DimensionSnapshot {
    std::int64_t source_lower_bound =
        0;                          ///< A2L 声明的下界（上游无语法 → 恒 0）
    std::uint64_t extent = 0;       ///< 该维元素个数
    std::uint64_t byte_stride = 0;  ///< 相邻元素间实际字节步长（由源数据推导）
};

/** 线性/有理函数系数包（LINEAR: [C,O,F]；RAT_FUNC: [N1,N2,N3,D1,D2,D3]）。 */
struct NumericCoefficientsSnapshot {
    double c = 0.0;   ///< LINEAR 比例项系数（COEFFS_LINEAR 首项 factor）
    double o = 0.0;   ///< LINEAR 加法偏移（COEFFS_LINEAR 次项 offset）
    double f = 0.0;   ///< LINEAR 常数项
    double n1 = 0.0;  ///< RAT_FUNC 分子二次项
    double n2 = 0.0;  ///< RAT_FUNC 分子一次项
    double n3 = 0.0;  ///< RAT_FUNC 分子常数项
    double d1 = 0.0;  ///< RAT_FUNC 分母二次项
    double d2 = 0.0;  ///< RAT_FUNC 分母一次项
    double d3 = 0.0;  ///< RAT_FUNC 分母常数项
};

/** 数值/文本转换表的单行（TAB_*）。 */
struct ConversionTableEntrySnapshot {
    double input_min = 0.0;  ///< 原始值区间下界
    double input_max = 0.0;  ///< 原始值区间上界（TAB_INTP 插值用）
    std::string
        output_text;  ///< 输出（文本表时为字符串，数值表为其十进制文本）
    bool numeric_output = false;  ///< 输出是否为数值（TAB_VERB 时为 false）
    double numeric_value = 0.0;   ///< numeric_output==true 时的物理值
};

/**
 * @brief 转换方法快照（B-8 tagged-variant，按 kind 选 payload）。
 */
struct ConversionSnapshot {
    std::string name;  ///< COMPU_METHOD 名（空串 = 无转换）
    std::string unit;  ///< REF_UNIT 单位名（可能为空）
    ConversionKindSnapshot kind = ConversionKindSnapshot::kNone;
    NumericCoefficientsSnapshot coeffs;  ///< kLinear / kRatFunc 有效
    std::vector<ConversionTableEntrySnapshot>
        table;            ///< kTabIntp / kTabNoIntp / kTabVerb 有效
    std::string formula;  ///< kFormulaUnsupported 时保留原文（仅展示）
    std::string
        status_string_ref;  ///< STATUS_STRING_REF（TAB_VERB 状态串表名，可空）
};

/**
 * @brief TYPEDEF_CHARACTERISTIC 的一个轴描述快照。
 * @details 轴容量与固定轴定义分别保留；调用方仅可在可证明的轴型/记录布局上
 *          开放索引访问，不得用缺失或冲突字段推导曲线长度。
 */
struct TypedefAxisDescrSnapshot {
    AxisTypeSnapshot axis_type = AxisTypeSnapshot::kUnknown;  ///< AXIS_DESCR 类型
    std::string input_quantity;                     ///< INPUT_QUANTITY 原文
    std::string compu_method_name;                  ///< COMPU_METHOD_REF 名
    ConversionSnapshot conversion;                       ///< 轴换算快照
    std::string phys_unit;                          ///< PHYS_UNIT 原文
    AsamDataTypeSnapshot data_type = AsamDataTypeSnapshot::kUnknown;  ///< 轴存储数据类型
    std::uint8_t element_size_bytes = 0;    ///< 轴存储元素宽度；未知时为0
    std::uint64_t max_axis_points = 0;      ///< MAX_AXIS_POINTS
    bool have_limit = false;                ///< 是否声明轴值限值
    double lower_limit = 0.0;               ///< 轴下限
    double upper_limit = 0.0;               ///< 轴上限
    std::string axis_pts_ref;               ///< AXIS_PTS_REF（可空）
    std::string curve_axis_ref;             ///< CURVE_AXIS_REF（可空）
    std::uint8_t deposit = 0;               ///< DEPOSIT 原始码
    bool has_fix_axis_par_dist = false;     ///< 是否声明 FIX_AXIS_PAR_DIST
    double fix_axis_offset = 0.0;           ///< 固定轴起始偏移
    double fix_axis_distance = 0.0;         ///< 固定轴等间距
    std::uint64_t fix_axis_points = 0;      ///< FIX_AXIS_PAR_DIST 点数
    std::vector<double> fixed_axis_values;  ///< FIX_AXIS_PAR_LIST 原值
};

/**
 * @brief 符号完整快照（B-13 键 module::symbol；B-1 地址三件套；B-3 类型宽度）。
 *
 * xcp_address 为 ECU_ADDRESS 原值（未经任何换算，B-1）。
 * element_size_bytes 为单元素字节宽（TYPE 显式映射，禁止 sizeof(enum)）。
 */
struct SymbolSnapshot {
    std::string module_name;  ///< 所属 MODULE 名
    std::string name;         ///< 符号名（A2L IDENTIFIER）
    std::string description;  ///< 描述文本（可空）
    SymbolKindSnapshot kind = SymbolKindSnapshot::kMeasurement;
    CharacteristicTypeSnapshot characteristic_type = CharacteristicTypeSnapshot::kNone;
    AsamDataTypeSnapshot data_type = AsamDataTypeSnapshot::kUnknown;
    std::uint64_t xcp_address = 0;  ///< ECU_ADDRESS 原值（B-1）
    std::uint8_t address_extension =
        0;  ///< ECU_ADDRESS_EXTENSION（8 位独立字段，不拼高位）
    std::uint8_t element_size_bytes = 0;   ///< 单元素字节宽（B-3）
    std::vector<DimensionSnapshot> dimensions;  ///< 维度表（标量时为空）
    ArrayOrderSnapshot array_order = ArrayOrderSnapshot::kUnknown;
    ByteOrderSnapshot byte_order = ByteOrderSnapshot::kUnknown;  ///< 来自 MOD_COMMON
    std::optional<std::uint32_t>
        daq_bit_offset;                       ///< BIT_OFFSET（DAQ 位偏，若有）
    std::uint64_t bit_mask = 0;               ///< BIT_MASK（0 = 未标注）
    std::optional<std::uint64_t> error_mask;  ///< ERROR_MASK（测量，若有）
    bool read_write = false;                  ///< READ_WRITE 标志
    ConversionSnapshot conversion;                 ///< COMPU_METHOD 快照
    std::string compu_method_name;   ///< 引用的 COMPU_METHOD 名（可空）
    std::string phys_unit;           ///< PHYS_UNIT 原文（可空）
    std::string ref_memory_segment;  ///< REF_MEMORY_SEGMENT 名（可空）
    bool have_limit = false;         ///< 是否给出 LIMITS
    double lower_limit = 0.0;        ///< 下界（have_limit 时有效）
    double upper_limit = 0.0;        ///< 上界（have_limit 时有效）
    /// @brief DEPOSIT 指向的 RECORD_LAYOUT 名（批次13；MEASUREMENT 恒空）
    std::string record_layout_name;
    /// @brief RECORD_LAYOUT 归一化类别（批次13，B-4/B-12；判定见枚举注释）
    RecordLayoutKindSnapshot record_layout_kind = RecordLayoutKindSnapshot::kNotProvided;
    /// @brief DAQ_EVENT fixed event 号列表（逐 MEASUREMENT 原始顺序透传）
    std::vector<std::uint16_t> daq_event_fixed;
    /// @brief DAQ_EVENT default event 号列表（逐 MEASUREMENT 原始顺序透传）
    std::vector<std::uint16_t> daq_event_default;
    /// @brief DAQ_EVENT available event 号列表（逐 MEASUREMENT 原始顺序透传）
    std::vector<std::uint16_t> daq_event_available;
    /// @brief DAQ_EVENT consistency event 号列表（v11 起；原始顺序透传）
    /// @details XCP 协议层 §4.1.5：MEASUREMENT 未声明 DEFAULT_EVENT_LIST 时，
    ///          该表即默认事件通道分配。空 = A2L 未声明。
    std::vector<std::uint16_t> daq_consistency_event;
};

/**
 * @brief DAQ 能力块快照（IF_DATA XCP DAQ 公共参数，源自 Daq::Get* 全族）。
 *
 * 各枚举存原始码值（与上游 a2l::xcp 枚举一一对应），由 bridge 映射到领域枚举：
 * type 0=STATIC/1=DYNAMIC；optimisation 0..5（DEFAULT/ODT16/ODT32/ODT64/
 * ALIGNMENT/MAX_ENTRY_SIZE）；address_extension_mode 0=FREE/1=ODT/3=DAQ；
 * identification_field_type
 * 0..3（ABSOLUTE/REL_BYTE/REL_WORD/REL_WORD_ALIGNED）； granularity
 * 1/2/4/8（BYTE/WORD/DWORD/DLONG）；overload 0=NONE/1=PID/2=EVENT。
 */
struct DaqCapsSnapshot {
    std::uint8_t type = 0;                    ///< 0=STATIC 1=DYNAMIC
    std::uint16_t max_daq = 0;                ///< MAX_DAQ
    std::uint16_t max_event_channel = 0;      ///< MAX_EVENT_CHANNEL
    std::uint8_t min_daq = 0;                 ///< MIN_DAQ
    std::uint8_t optimisation = 0;            ///< OPTIMISATION_TYPE 原始码
    std::uint8_t address_extension_mode = 0;  ///< ADDRESS_EXTENSION 原始码
    std::uint8_t identification_field_type =
        0;                         ///< IDENTIFICATION_FIELD_TYPE 原始码
    std::uint8_t granularity = 1;  ///< GRANULARITY_ODT_ENTRY_SIZE_DAQ（字节）
    std::uint8_t max_odt_entry_size = 0;  ///< MAX_ODT_ENTRY_SIZE
    std::uint8_t overload_indicator = 0;  ///< OVERLOAD_INDICATION 原始码
    bool prescaler_supported = false;     ///< PRESCALER_SUPPORTED
    bool resume_supported = false;        ///< RESUME_SUPPORTED
    bool store_daq_supported = false;     ///< STORE_DAQ_SUPPORTED
    bool dto_ctr_supported = false;       ///< DTO_CTR_SUPPORTED
    bool pid_off_supported = false;       ///< PID_OFF_SUPPORTED
    bool odt_strict = false;              ///< OPTIMISATION_TYPE_ODT_STRICT
    std::optional<std::uint32_t>
        timestamp_size_bits;  ///< TIMESTAMP_SIZE（字节数×8；未声明为 nullopt）
};

/**
 * @brief EVENT 通道快照（IF_DATA XCP DAQ 内的 d_event 块）。
 *
 * time_cycle/time_unit 为原始码（上游 uint8 直存）；本仓库无 TIME_UNIT 码表
 * （XCP 规范仅说明周期=TIME_CYCLE×TIME_UNIT），因此 cycle_time_us 换算留待
 * 码表落地，bridge 侧 cycle_time_us 当前保持 0（不臆造换算）。
 */
struct EventChannelSnapshot {
    std::string name;          ///< EVENT 通道名（IDENT 或 STRING）
    std::string short_name;    ///< 短名
    std::uint16_t number = 0;  ///< 通道号（DAQ_LIST 的 EVENT_FIXED 引用它）
    std::uint8_t type = 1;     ///< 1=DAQ 2=STIM 3=DAQ_STIM
    std::uint8_t max_daq_list = 0;  ///< MAX_DAQ_LIST（0xFF=无限制）
    std::uint8_t time_cycle = 0;    ///< TIME_CYCLE 原始码
    std::uint8_t time_unit = 0;     ///< TIME_UNIT 原始码
    std::uint8_t priority = 0;      ///< 优先级（0xFF 最高）
    std::optional<std::uint8_t>
        consistency;  ///< CONSISTENCY 原始码（0=DAQ 1=EVENT 2=ODT 3=NONE）
};

/**
 * @brief 同一参数在 XCP 与 XCPplus 块取值不同时的差异记录（§6.3-A）。
 */
struct XcpPlusConflictSnapshot {
    std::string parameter;      ///< 参数名（如 MAX_CTO/BYTE_ORDER/UDP_PORT）
    std::string xcp_value;      ///< plain XCP 块取值（文本）
    std::string xcpplus_value;  ///< XCPplus 块取值（文本，以它为准）
};

/**
 * @brief 单个传输层端点的完整事实（v10 起逐实例给出）
 *
 * @details v9 只有把首个实例摊平到 `IfDataXcpSnapshot::endpoint_*` 的一套字段，
 *          多实例时第二个端点的事实（端口/主机/对齐/版本）在 SDK 边界即
 *          丢失。本结构是那些字段的"可重复版本"：`IfDataXcpSnapshot::endpoints`
 *          按 A2L 声明顺序装 N 个，`endpoint_*` 仍镜像第一个。
 */
struct IfDataXcpEndpointSnapshot {
    /// @brief 该端点所属的传输层类别（每个端点自带，故同一向量可混合）
    /// @details v10 起 `IfDataXcpSnapshot::endpoints` 会同时给出 UDP 与 TCP 端点：
    ///          同一个 IF_DATA 块里两种传输层可以并存，若端点不自带类别，
    ///          消费方只能靠"整块的 transport 字段"猜测，多类别时会错判。
    XcpTransportSnapshot transport = XcpTransportSnapshot::kNone;
    /// @brief 端点端口（`XCP_ON_TCP_IP`/`XCP_ON_UDP_IP` 的第二个参数）
    std::uint16_t port = 0;
    /// @brief 主机名（`HOST_NAME` 原值；可空）
    std::string host_name;
    /// @brief IPv4 地址（`ADDRESS` 原值；可空）
    std::string ipv4_address;
    /// @brief IPv6 地址（`IPV6` 原值；可空）
    std::string ipv6_address;
    /// @brief `PACKET_ALIGNMENT` 上游**原始码**（0/1/2 = 8/16/32 bit）
    /// @details 与 `IfDataXcpSnapshot::endpoint_packet_alignment` 同口径：原码透传，
    ///          位宽换算归桥接层；必须配合 `alignment_declared` 使用。
    std::uint8_t packet_alignment = 0;
    /// @brief A2L 是否**显式声明**了 `PACKET_ALIGNMENT`
    /// @details 为 false 时，`packet_alignment` 只是 AML 默认值，不是证据；
    ///          消费方不得据此推断 Wire Profile。
    bool alignment_declared = false;
    /// @brief `OPTIONAL_TL_SUBCMD` 声明的子命令码（上游已识别项）
    /// @details 空列表不代表 A2L 未声明：上游对未识别名静默丢弃。
    std::vector<std::uint8_t> sub_commands;
    /// @brief 端点所在 IF_DATA 块声明的 `PROTOCOL_LAYER VERSION`（0=未声明）
    std::uint16_t protocol_version = 0;
    /// @brief 传输层段自身版本号（`XCP_ON_*` 块首字段；0=未声明）
    /// @details 这是 Transport Layer 版本，与 `protocol_version`（Protocol
    ///          Layer）是两个独立事实，不得互相冒充。
    std::uint16_t transport_version = 0;
};

/**
 * @brief IF_DATA XCP 公共参数快照（§6.3-A 优先级：XCPplus > XCP）。
 */
struct IfDataXcpSnapshot {
    bool present = false;        ///< 是否存在有效的 IF_DATA XCP/XCPplus 块
    bool from_xcp_plus = false;  ///< true = 取自 XCPplus 块（§6.3-A）
    bool ambiguous = false;      ///< 多 MODULE 块且未指定 active_module（B-17）
    std::string module_name;     ///< 来源 MODULE 名（B-17 module scope）
    std::uint16_t protocol_version = 0;  ///< PROTOCOL_LAYER VERSION
    std::uint8_t max_cto = 0;            ///< MAX_CTO
    std::uint16_t max_dto = 0;           ///< MAX_DTO
    ByteOrderSnapshot byte_order =
        ByteOrderSnapshot::kUnknown;  ///< PROTOCOL_LAYER BYTEORDER
    std::uint8_t address_granularity =
        0;  ///< ADDRESS_GRANULARITY：1/2/4（0=未标注）
    std::uint8_t default_byte_order =
        0;  ///< BYTE_ORDER 数值编码（MSB_LAST=0/MSB_FIRST=1）
    XcpTransportSnapshot transport = XcpTransportSnapshot::kNone;  ///< 首个传输层实例类型
    // ---- 以下 4 个 `udp_*` 字段自 v9 起 deprecated（保留一个兼容周期）----
    // 请改用对应的 `endpoint_*` 字段：UdpIp 时两者内容一致，TcpIp 时这 4 个
    // 字段恒为空/0（**不再**被 TCP 端点借用）。本期不删除，以便消费方平滑迁移。
    /// @deprecated 改用 `endpoint_port`
    std::uint16_t udp_port =
        0;                 ///< XCPonUDP/IP 端口（transport==kUdpIp 时有效）
    /// @deprecated 改用 `endpoint_host_name` / `endpoint_ipv4_address`
    std::string udp_host;  ///< XCPonUDP/IP 主机名/IP（可空）
    /// @brief PACKET_ALIGNMENT 上游**原始码**（批次12，不做语义换算）
    /// @deprecated 改用 `endpoint_packet_alignment` + `endpoint_alignment_declared`
    /// @details 0/1/2 = 8/16/32 bit（上游 `UdpPacketAlignment`）。上游
    /// `SetPacketAlignment()` 对非 `PACKET_ALIGNMENT_8/16/32` 的字面量
    /// **静默保持默认 0**，故 0 无法区分“未声明”与“声明了非法值”
    /// （设计 §6.3 已知限制）。位宽换算由桥接层承担。
    std::uint8_t udp_packet_alignment = 0;
    /// @brief `OPTIONAL_TL_SUBCMD <IDENT>` 声明的子命令码（批次12）
    /// @deprecated 改用 `endpoint_sub_commands`
    /// @details 原值透传（0xFA/0xFC/0xFD/0xFF）；上游对未识别名静默丢弃，
    ///          故本列表只含上游已识别项，空不代表 A2L 未声明。
    std::vector<std::uint8_t> udp_sub_commands;

    // ---- v10：逐实例端点列表（多实例的权威来源）----
    /// @brief 该类传输层的**全部**端点实例，按 A2L 声明顺序
    /// @details v10 起这是端点事实的权威来源：长度即实例数（等价于
    ///          `endpoint_instance_count`）。下游 `endpoint_*` 一组字段只是
    ///          `endpoints.front()` 的镜像（兼容 v9 消费方），**多实例场景
    ///          必须读本列表**，否则会漏掉第二及以后的实例。
    std::vector<IfDataXcpEndpointSnapshot> endpoints;

    // ---- v9（自 v10 起 deprecated）：首个实例的摊平视图 ----
    //
    // 下面这组 `endpoint_*` 字段一律等于 `endpoints.front()` 的对应项，
    // 仅为兼容尚未迁移的消费方而保留；新代码请直接遍历 `endpoints`。
    //
    // 设计意图（批次 B-T4）：此前 TCP 端点无任何专属字段，`transport` 虽能
    // 报出 kTcpIp，但端口/主机/对齐/子命令全部落在 `udp_*` 名下，消费方只能
    // 去读名字带 udp 的字段来拿 TCP 端点，语义与命名直接冲突。v9 起改用
    // 与传输层无关的 `endpoint_*` 命名，并按 `transport` 取值决定由哪一类
    // 实例填充。旧的 `udp_*` 保留一个兼容周期，见下方 deprecated 标注。

    /// @brief 端点端口（XCPonTCP/IP 或 XCPonUDP/IP 的首个实例）
    std::uint16_t endpoint_port = 0;
    /// @brief 端点主机名（`HOST_NAME` 原值；可空）
    std::string endpoint_host_name;
    /// @brief 端点 IPv4 地址（`ADDRESS` 原值；可空）
    std::string endpoint_ipv4_address;
    /// @brief 端点 IPv6 地址（`IPV6` 原值；可空）
    std::string endpoint_ipv6_address;
    /// @brief `PACKET_ALIGNMENT` 上游**原始码**（0/1/2 = 8/16/32 bit）
    /// @details 与 `udp_packet_alignment` 同一口径：原码透传，位宽换算归
    ///          桥接层。**0 无法区分"未声明"与"声明了非法值"**（上游
    ///          `SetPacketAlignment()` 对未识别字面量静默保持默认 0），
    ///          故必须配合 `endpoint_alignment_declared` 使用。
    std::uint8_t endpoint_packet_alignment = 0;
    /// @brief A2L 是否**显式声明**了 `PACKET_ALIGNMENT`
    /// @details 批次 B-T4 新增判别位。计划 §7.2 明确要求区分"未声明"与
    ///          "声明了 8 bit"：`XCPlite` 生成的 A2L 可能整块不写
    ///          `PACKET_ALIGNMENT`，而上游对未声明的默认值恰是 8 bit(0)。
    ///          若只看 `endpoint_packet_alignment == 0` 就断言"ECU 用 8 bit
    ///          对齐"，等于把 AML 默认值当作声明事实——**该位为 false 时，
    ///          消费方不得据 alignment 推断 Wire Profile**。
    bool endpoint_alignment_declared = false;
    /// @brief `OPTIONAL_TL_SUBCMD <IDENT>` 声明的子命令码
    /// @details 原值透传。**注意上游表含空槽**：子命令码 = `0xFA + index`，
    ///          而 `XcpOnTcpIp`/`XcpOnUdpIp` 的 `kCmdList` 内有空字符串槽位
    ///          （`xcponudpip.cpp` 为 0xFB/0xFE，`xcpontcpip.cpp` 因相邻字符串
    ///          字面量拼接只剩 0xFD），空槽对应的码值**永远取不到**。故本
    ///          列表只含上游实际可识别的项，**空不代表 A2L 未声明**。
    std::vector<std::uint8_t> endpoint_sub_commands;
    /// @brief A2L 中该类传输层实例的个数（多实例不建模，仅报数量）
    /// @details 计划 §7.3："多个 TCP 实例且 CLI 未覆盖时 fail closed"。
    ///          上表各 `endpoint_*` 字段一律取自**首个实例**，本计数用于让
    ///          消费方察觉"存在多个实例因而首个可能不是想要的"。
    std::uint32_t endpoint_instance_count = 0;
    /// @brief 端点所在 IF_DATA 块声明的 `PROTOCOL_LAYER VERSION`
    /// @details 与顶层 `protocol_version` 同源（端点级冗余一份，便于消费方
    ///          在不解析协议层块的前提下拿到版本证据）。0 = 未声明。
    std::uint16_t endpoint_protocol_version = 0;
    /// @brief 传输层段自身版本号（`XCP_ON_*` 块首字段）
    /// @details 如 `/begin XCP_ON_TCP_IP 0x0104 5000` 中的 `0x0104`。这是
    ///          **Transport Layer 版本**，与 `protocol_version`（Protocol
    ///          Layer）是两个独立事实，不得互相冒充。0 = 未声明。
    std::uint16_t endpoint_transport_version = 0;
    std::optional<double>
        resource_mask;  ///< 暂不透出的资源位图（保留扩展位，当前不用）
    // ---- 批次10 扩展（B-16/B-17/§6.1/§6.3-A 数据补全） ----
    std::array<std::uint16_t, 7> timers =
        {};  ///< PROTOCOL_LAYER t1..t7（毫秒；0=未声明）
    std::vector<std::uint8_t>
        optional_commands;  ///< OPTIONAL_CMD 声明的命令码（XCP 标准码）
    std::string
        seed_and_key_function;    ///< SEED_AND_KEY_EXTERNAL_FUNCTION（文件名）
    bool has_ecu_states = false;  ///< 是否声明 ECUSTATE 块
    std::optional<DaqCapsSnapshot> daq_caps;   ///< DAQ 能力块（声明了 DAQ 才有效）
    std::vector<EventChannelSnapshot> events;  ///< EVENT 通道列表
    std::vector<XcpPlusConflictSnapshot>
        plus_conflicts;  ///< XCP vs XCPplus 同参数差异（以 XCPplus 为准，Info
                         ///< 级）
};

/**
 * @brief DAQ 列表中的单个 ODT 条目快照（冻结布局来源）。
 */
struct OdtEntrySnapshot {
    std::uint8_t number = 0;             ///< 条目号（1 基）
    std::uint64_t address = 0;           ///< 条目地址（ECU 地址空间）
    std::uint8_t address_extension = 0;  ///< 地址扩展字节
    std::uint8_t size = 0;               ///< 本条目字节数
    std::uint8_t bit_offset = 0;         ///< 位偏（BIT_OFFSET，0 = 无）
};

/**
 * @brief 单个 ODT 快照。
 */
struct OdtSnapshot {
    std::uint8_t number = 0;           ///< ODT 号（1 基）
    std::vector<OdtEntrySnapshot> entries;  ///< ODT 条目列表
};

/**
 * @brief 预定义 DAQ_LIST 快照（IF_DATA XCP DAQ_LIST ... PREDEFINED）。
 */
struct DaqListSnapshot {
    std::uint16_t number = 0;  ///< DAQ 通道号 EPK
    DaqListTypeSnapshot type = DaqListTypeSnapshot::kUnknown;
    std::optional<std::uint8_t> max_odt;          ///< MAX_ODT（若声明）
    std::optional<std::uint8_t> max_odt_entries;  ///< MAX_ODT_ENTRY（若声明）
    std::optional<std::uint8_t> first_pid;        ///< FIRST_PID（若声明）
    std::optional<std::uint16_t> event_fixed;     ///< EVENT_FIXED（若声明）
    bool daq_packed_mode_supported = false;       ///< DAQ_PACKED_MODE_SUPPORTED
    std::vector<OdtSnapshot> predefined_odts;  ///< PREDEFINED 展开后的 ODT 列表
};

/**
 * @brief TYPEDEF_STRUCTURE 的单个成员元数据（批次13，B-12）。
 * @details 只保存声明本身给出的信息，**不递归展开** `Typedef` 指向的类型，
 *          也不据此推导可读写布局（首版 STRUCTURE 一律不可读写）。
 */
struct StructMemberSnapshot {
    std::string name;          ///< 成员名（A2lStructureComponent::Name）
    std::string typedef_name;  ///< 引用的 TYPEDEF 名（空=非结构成员引用）
    std::uint64_t address_offset = 0;  ///< ADDRESS_OFFSET（结构起始为基准）
    std::uint8_t address_type = 0;     ///< A2lAddressType 原始码
    std::uint8_t layout = 0;           ///< A2lLayout 原始码
    std::vector<std::uint64_t> matrix_dim;  ///< MATRIX_DIM（原样透传）
};

/**
 * @brief TYPEDEF_STRUCTURE / INSTANCE 元数据快照（批次13，B-12）。
 * @details 一条记录要么是 TYPEDEF_STRUCTURE（`is_instance=false`，有
 * `size_bytes` 与 `members`），要么是 INSTANCE（`is_instance=true`，有
 * `ref_typedef` 与 `address`）。两者都只做"识别与展示"，不参与寻址与换算。
 */
struct StructInfoSnapshot {
    std::string name;          ///< 对象名（A2lObject::Name）
    std::string description;   ///< 描述文本（A2lObject::Description）
    std::string module_name;   ///< 所属 MODULE（B-17 module scope）
    bool is_instance = false;  ///< true=INSTANCE，false=TYPEDEF_STRUCTURE
    std::string ref_typedef;   ///< INSTANCE 引用的 TYPEDEF 名；结构体自身为空
    std::uint64_t size_bytes =
        0;  ///< Structure::Size()；INSTANCE 固定 0（不可证）
    std::uint64_t address = 0;  ///< INSTANCE 的 ECU_ADDRESS 原值（B-1 口径）
    /// @brief INSTANCE 的 ECU_ADDRESS_EXTENSION 原值（批次15，F5；v5 起有值）
    /// @details 上游 A2lObject::EcuAddressExtension() 明确存在
    ///          （include/a2l/a2lobject.h:57/60），但 v4 的 DTO 没有这个字段，
    ///          于是分段地址 ECU 上实例地址只剩 32 位 —— 拿它去读会**静默指到
    ///          另一段内存**，而地址本身看起来完全合法（缺陷证据见
    ///          code-plan/A2L_集成_R4_遗留修复计划_批次15.md §1 L5）。
    ///          TYPEDEF_STRUCTURE 无地址，本字段对它恒 0。
    std::uint8_t address_extension = 0;
    std::string ref_memory_segment;  ///< REF_MEMORY_SEGMENT（可空）
    std::uint8_t address_type = 0;   ///< A2lAddressType 原始码
    std::uint8_t layout = 0;         ///< A2lLayout 原始码
    bool read_write = false;         ///< INSTANCE 的 READ_WRITE 声明
    /// @brief INSTANCE 的 MATRIX_DIM 原值（批次18，STRUCTLEAF 16-B；v6 起有值）
    /// @details 上游 A2lObject::MatrixDim() 对 INSTANCE 同样生效
    ///          （src/a2lparser.y:871 的实例属性规则显式接收 MATRIX_DIM）。
    ///          v5 的 DTO 丢了这一事实，导致"结构体数组实例"只剩第 0 个元素
    ///          可寻址 —— 桥接层的叶子展开必须有它。声明顺序即线性索引顺序
    ///          （INDEX_MAP 暂不解析，与标量成员数组同一口径）。
    ///          TYPEDEF_STRUCTURE 无本属性，对它恒空。
    std::vector<std::uint64_t> matrix_dim;
    /// @brief INSTANCE IF_DATA XCP DAQ_EVENT 中原始
    /// FIXED_EVENT_LIST；结构定义恒空
    std::vector<std::uint16_t> daq_event_fixed;
    /// @brief INSTANCE IF_DATA XCP DAQ_EVENT 中原始
    /// DEFAULT_EVENT_LIST（v11 起）；结构定义恒空
    /// @details 与 MEASUREMENT 同口径，仅供上层做事件来源降级
    ///          （FIXED 缺失时的合法来源），不得当作固定事件使用。
    std::vector<std::uint16_t> daq_event_default;
    /// @brief INSTANCE IF_DATA XCP DAQ_EVENT 中原始
    /// AVAILABLE_EVENT_LIST（v11 起）；结构定义恒空
    /// @details 仅用于自洽性校验（DEFAULT/CONSISTENCY 必须是它的子集），
    ///          不参与事件选择。
    std::vector<std::uint16_t> daq_event_available;
    /// @brief INSTANCE IF_DATA XCP DAQ_EVENT 中原始
    /// CONSISTENCY_EVENT_LIST（v11 起）；结构定义恒空
    /// @details 与 `daq_event_fixed` 同源同口径，仅本表本身；上层需要兜底
    ///          语义（无 DEFAULT 时用 CONSISTENCY）时自行按规则组合。
    std::vector<std::uint16_t> daq_consistency_event;
    std::vector<StructMemberSnapshot> members;  ///< 成员元数据（不展开）
};

/**
 * @brief TYPEDEF_MEASUREMENT 事实快照（批次18，STRUCTLEAF 16-A）。
 * @details 只保存 TYPEDEF_MEASUREMENT 声明本身可证的类型/换算/边界/维度等事实；
 *          conversion 内嵌快照与 SymbolSnapshot 同一口径（BuildConversion 复用），
 *          **不**推导成员地址、**不**递归结构体 —— 叶子展开归桥接层
 *          StructureLayoutResolver（批次16 §2 职责划分）。
 */
struct TypedefMeasurementSnapshot {
    std::string name;         ///< TYPEDEF_MEASUREMENT 名（如 M_word_field）
    std::string description;  ///< 描述文本（可空）
    std::string module_name;  ///< 所属 MODULE（B-17 module scope）
    AsamDataTypeSnapshot data_type =
        AsamDataTypeSnapshot::kUnknown;  ///< 数据类型（MapDataType 同口径）
    std::uint8_t element_size_bytes =
        0;  ///< 单元素字节宽（B-3 显式映射；0 = 未知，禁止猜）
    std::string compu_method_name;  ///< COMPU_METHOD 引用名（原样，可空）
    ConversionSnapshot conversion;       ///< 内嵌换算快照（与 SymbolSnapshot 同口径）
    std::string phys_unit;          ///< PHYS_UNIT 原文（可空）
    ByteOrderSnapshot byte_order =
        ByteOrderSnapshot::kUnknown;  ///< 块内 BYTE_ORDER 声明（UNKNOWN=继承模块）
    std::vector<std::uint64_t> matrix_dim;  ///< MATRIX_DIM（原样透传，可空）
    std::uint64_t resolution = 0;           ///< RESOLUTION 原值
    double accuracy = 0.0;                  ///< ACCURACY 原值
    bool have_limit = false;                ///< 是否给出 LIMITS
    double lower_limit = 0.0;               ///< 下界（have_limit 时有效）
    double upper_limit = 0.0;               ///< 上界（have_limit 时有效）
    std::uint64_t bit_mask = 0;             ///< BIT_MASK（0 = 未标注）
    std::uint8_t address_type = 0;          ///< A2lAddressType 原始码
    std::uint8_t layout = 0;                ///< A2lLayout 原始码
    bool read_write = false;                ///< READ_WRITE 声明
};

/**
 * @brief TYPEDEF_CHARACTERISTIC 的类型事实快照。
 * @details 不含实例地址或实例写权限；实例级 READ_WRITE 与内存页权限必须在桥接
 *          和运行时单独核验。固定轴/记录布局不可证时保留原始未知状态，由消费方拒绝。
 */
struct TypedefCharacteristicSnapshot {
    std::string name;         ///< TYPEDEF_CHARACTERISTIC 名
    std::string description;  ///< 描述文本（可空）
    std::string module_name;  ///< 所属 MODULE
    CharacteristicTypeSnapshot characteristic_type = CharacteristicTypeSnapshot::kNone;
    AsamDataTypeSnapshot data_type =
        AsamDataTypeSnapshot::kUnknown;        ///< FNC_VALUES元素类型
    std::uint8_t element_size_bytes = 0;  ///< 单元素宽度；不可证时为0
    std::string compu_method_name;        ///< COMPU_METHOD引用名
    ConversionSnapshot conversion;             ///< COMPU_METHOD快照
    std::string phys_unit;                ///< PHYS_UNIT原文
    ByteOrderSnapshot byte_order = ByteOrderSnapshot::kUnknown;  ///< BYTE_ORDER原始含义
    std::vector<std::uint64_t> matrix_dim;             ///< MATRIX_DIM原值
    bool have_limit = false;                           ///< 是否声明LIMITS
    double lower_limit = 0.0;                          ///< 下限
    double upper_limit = 0.0;                          ///< 上限
    std::uint64_t bit_mask = 0;                        ///< BIT_MASK原值
    std::string record_layout_name;  ///< DEPOSIT引用的RECORD_LAYOUT名
    RecordLayoutKindSnapshot record_layout_kind = RecordLayoutKindSnapshot::kNotProvided;
    std::vector<TypedefAxisDescrSnapshot> axis_descriptions;  ///< AXIS_DESCR快照
};

/// @brief A2L XCP PAGE 的写访问属性；显式映射上游WriteAccessType。
enum class XcpPageWriteAccessSnapshot : std::uint8_t {
    kNotAllowed,
    kWithoutEcuOnly,
    kWithEcuOnly,
    kDontCare,
    kUnknown,
};

/** @brief MEMORY_SEGMENT 中一个 XCP PAGE 的静态权限声明。 */
struct MemoryPageSnapshot {
    std::uint8_t number = 0;                ///< PAGE number
    std::uint8_t ecu_access_type = 0;       ///< a2llib EcuAccessType原始码
    std::uint8_t xcp_read_access_type = 0;  ///< a2llib ReadAccessType原始码
    XcpPageWriteAccessSnapshot xcp_write_access_type =
        XcpPageWriteAccessSnapshot::kUnknown;       ///< XCP写访问属性（显式映射）
    std::optional<std::uint8_t> init_segment;  ///< INIT_SEGMENT（可空）
};

/**
 * @brief MEMORY_SEGMENT 地址范围和 XCP PAG 静态声明。
 * @details `has_xcp_segment=false` 时不得推导 segment/page 号或写权限。
 */
struct MemorySegmentSnapshot {
    std::string name;              ///< MEMORY_SEGMENT 名
    std::string description;       ///< 描述文本（可空）
    std::string module_name;       ///< 所属 MODULE
    std::uint64_t address = 0;     ///< MEMORY_SEGMENT 起始地址
    std::uint64_t size = 0;        ///< MEMORY_SEGMENT 字节长度
    bool has_xcp_segment = false;  ///< 是否成功解析有效的 IF_DATA XCP SEGMENT
    std::uint8_t segment_number = 0;     ///< XCP SEGMENT number
    std::uint8_t number_of_pages = 0;    ///< XCP SEGMENT number_of_pages
    std::uint8_t address_extension = 0;  ///< XCP SEGMENT address_extension
    std::vector<MemoryPageSnapshot> pages;    ///< 静态 PAGE 权限列表
};

}  // namespace calmcar::xcp::a2l

namespace calmcar::xcp::a2l {
class A2lLoader;  // 装载器（a2l_loader.hpp）；此处仅作引用参数
}  // namespace calmcar::xcp::a2l

namespace calmcar::xcp::a2l::detail {

/**
 * @brief ErrorCode → 桥接层 ErrorCode（B-19）
 * @param code 装载器返回的错误码（领域错误码）
 * @param fallback_phase 无法归因时的默认阶段
 */
[[nodiscard]] Error MapSdkError(ErrorCode code,
                                Phase fallback_phase, std::string_view message);

/// @brief SymbolSnapshot → SymbolInfo（含 B-3 显式类型映射与换算载荷转换）
[[nodiscard]] SymbolInfo ConvertSymbol(const SymbolSnapshot& dto);

/**
 * @brief StructInfoSnapshot → SymbolInfo（批次13，B-12：STRUCTURE/INSTANCE 元数据）
 * @details 只落"可识别"的字段：kind=Structure、data_type=Unknown、
 *          element_size_bytes=0（不可证 → 0，禁止猜宽度），INSTANCE 的
 *          ECU_ADDRESS 原值进 xcp_address（B-1 口径）。成员清单不展开为
 *          SymbolInfo 字段（首版边界），成员数与引用 TYPEDEF 名写进
 *          description 供展示。
 */
[[nodiscard]] SymbolInfo ConvertStructure(const StructInfoSnapshot& dto);

/// @brief
/// TYPEDEF_CHARACTERISTIC类型事实→领域符号基类（实例权限不从typedef推导）。
[[nodiscard]] SymbolInfo ConvertTypedefCharacteristic(
    const TypedefCharacteristicSnapshot& dto);

/// @brief MEMORY_SEGMENT及PAGE静态访问事实→领域类型。
[[nodiscard]] MemorySegmentInfo ConvertMemorySegment(
    const MemorySegmentSnapshot& dto);

/**
 * @brief SymbolSnapshot 的 RECORD_LAYOUT 字段 → 领域 RecordLayoutInfo（批次13 接线）
 * @param dto SDK 符号快照
 * @param out 命中时填充（kind/name/writable）
 * @return false = SDK 未给出版式类别（kNotProvided：无 DEPOSIT 或模块内查不到
 *         版式）。**此时调用方不得调用可执行性判定器**——"无版式信息"不等于
 *         "版式不可执行"，数值读写仍由 B-3 元素宽度门拒绝。
 */
bool ConvertRecordLayoutInfo(const SymbolSnapshot& dto,
                             RecordLayoutInfo* out);

/// @brief AsamDataTypeSnapshot → 领域类型（Boolean/BitText/String 归 Unknown，B-3）
[[nodiscard]] AsamDataType ConvertDataType(
    AsamDataTypeSnapshot dto) noexcept;

/// @brief CharacteristicTypeSnapshot → 领域枚举（B-11）
[[nodiscard]] CharacteristicType ConvertCharType(
    CharacteristicTypeSnapshot dto) noexcept;

/// @brief ConversionSnapshot → ConversionInfo（tagged payload，B-8）
[[nodiscard]] ConversionInfo ConvertConversion(
    const ConversionSnapshot& dto);

/// @brief IfDataXcpSnapshot → ProtocolLayerInfo + TransportEndpoint
void ConvertIfDataXcp(const IfDataXcpSnapshot& dto, ProtocolLayerInfo* layer,
                      std::vector<TransportEndpoint>* transports) noexcept;

/// @brief DaqListSnapshot → DaqListLayout（STATIC 预定义列表冻结，B-5/B-7）
[[nodiscard]] DaqListLayout ConvertDaqList(const DaqListSnapshot& dto);

/// @brief DaqCapsSnapshot → DaqInfo（原始码显式枚举映射，禁止序号推断，批次10）
[[nodiscard]] DaqInfo ConvertDaqCaps(const DaqCapsSnapshot& dto);

/// @brief EventChannelSnapshot → EventChannelInfo（原始码透传；daq_list_numbers
/// 由调用方回填，批次10）
[[nodiscard]] EventChannelInfo ConvertEventSnapshot(
    const EventChannelSnapshot& dto);

/// @brief ByteOrderSnapshot → 领域 ByteOrder（未知值回落 MsbLast 由调用方先行校验）
[[nodiscard]] ByteOrder ConvertByteOrder(ByteOrderSnapshot dto) noexcept;

/// @brief 规范键拼接：module::name（B-13/B-17）
[[nodiscard]] std::string MakeQualifiedKey(std::string_view module_name,
                                           std::string_view symbol_name);

/**
 * @class A2lDatabaseImpl
 * @brief 快照数据库前置声明（定义见 a2l_database_impl.cpp）
 */
class A2lDatabaseImpl;

/**
 * @brief 工厂：由 SDK DTO 全量列表构建快照数据库并建立地址反查索引
 * @param dtos MEASUREMENT/CHARACTERISTIC 符号快照
 * @param structs TYPEDEF_STRUCTURE/INSTANCE 元数据快照（批次13，B-12）
 * @param record_layouts 规范键 → RECORD_LAYOUT 元数据（批次13 R3 接线；
 *        只含 SDK 给出类别的 CHARACTERISTIC）
 * @param leaf_symbols 结构体成员叶子（批次18，STRUCTLEAF；由
 *        BuildStructureLeaves 解析产出）
 * @param leaf_warnings 叶子解析的不可证拒绝告警（批次18，随快照发布）
 * @param memory_segments MEMORY_SEGMENT地址范围与静态XCP PAGE信息
 */
[[nodiscard]] std::unique_ptr<A2lDatabaseImpl> MakeDatabase(
    std::vector<SymbolSnapshot> dtos,
    std::vector<StructInfoSnapshot> structs,
    std::unordered_map<std::string, RecordLayoutInfo> record_layouts,
    std::vector<SymbolInfo> leaf_symbols,
    std::vector<LoadWarning> leaf_warnings,
    std::vector<MemorySegmentInfo> memory_segments);

/// @brief 按基地址反查规范符号名；无匹配或歧义地址返回空串（禁止猜测归属）
[[nodiscard]] std::string FindByAddress(const A2lDatabaseImpl& db,
                                        std::uint64_t address);

/**
 * @brief 按基地址列出全部候选规范名（批次14，B-6 保留 aliases）
 * @details 与 FindByAddress 的区别：歧义地址在本函数里**照单全收**，
 *          归属判定仍交给调用方（不猜与留痕是两件事）。
 */
[[nodiscard]] std::vector<std::string> FindAllByAddress(
    const A2lDatabaseImpl& db, std::uint64_t address);

/// @brief 用数据库地址索引回填布局条目的符号归属（歧义地址留空）
void ResolveDaqListSymbols(std::vector<DaqListLayout>* lists,
                           const A2lDatabaseImpl& db);

/// @brief 工厂：装配冻结布局解码器（门面 CreateDaqLayout 调用）
[[nodiscard]] std::unique_ptr<IDaqLayout> MakeDaqLayout(
    DaqLayoutSnapshot snapshot, const IA2lDatabase* db);

/**
 * @brief 由本端 WRITE_DAQ 账本构建不可变布局快照（批次14，B-6）
 * @param ledger 账本条目（顺序不限，内部按 (daq, odt, entry) 归一化）
 * @param generation 配置代际（来自 `XcpMaster::DaqConfigGeneration()`）
 * @param db 桥接层快照数据库（按地址回填归属符号与 aliases）
 * @details 账本为空时返回"无路由的空快照"，解码一律 `InvalidLayout`——
 *          B-6 的"无实际账本 → 只交 raw，不猜顺序"就落在这里。
 */
[[nodiscard]] DaqLayoutSnapshot BuildSnapshotFromLedger(
    const std::vector<DaqLedgerEntryView>& ledger, std::uint32_t generation,
    const A2lDatabaseImpl& db);

/**
 * @brief 由 ECU 回读（READ_DAQ + 各列表 FIRST_PID）构建快照（B-6，T14-10）
 * @param readback `READ_DAQ` 逐条回读的 Entry（顺序不限，内部归一化）
 * @param list_pids 各列表 FIRST_PID（缺项的列表不生成 PID 路由）
 * @param generation 配置代际
 * @param db 符号数据库（按地址回填归属符号与 aliases）
 * @details 与 `BuildSnapshotFromLedger` 的分工：账本用于**可配置**列表
 *          （本端下发了什么就是什么），回读用于 **PREDEFINED** 列表
 *          （布局由 ECU 固化，只有 READ_DAQ 能证）。两者都产出 `routes`，
 *          解码一律按 PID → 单个 ODT 路由。回读为空 → 空快照 → 解码
 *          `InvalidLayout`（B-6 不猜）。
 */
[[nodiscard]] DaqLayoutSnapshot BuildSnapshotFromEcuReadback(
    const std::vector<DaqReadbackEntry>& readback,
    const std::vector<DaqListPid>& list_pids, std::uint32_t generation,
    const A2lDatabaseImpl& db);

/**
 * @brief 由 SDK 快照组装 IF_DATA XCP 领域信息（定义见 if_data_xcp_impl.cpp）
 * @param doc 已加载完成的 SDK 文档对象
 * @param require_if_data_xcp 缺失时是否判为错误（LoadOptions 透传）
 */
[[nodiscard]] Result<IfDataXcpInfo> BuildIfDataXcp(A2lLoader& doc,
                                                   bool require_if_data_xcp);


// ---------------------------------------------------------------------------
// 快照构建器（定义在 a2l_mapping.cpp；供 a2l_loader.hpp 的 BuildSnapshots 调用）
// ---------------------------------------------------------------------------

/// @brief 传输层类型判定（首个传输层块，顺序固定保证确定性）
XcpTransportSnapshot PickTransport(const ::a2l::xcp::XcpDataBlock& blk);
/// @brief COMPU_METHOD → 换算快照（B-8：FORM 公式不执行，返回 UnsupportedConversion 事实）
ConversionSnapshot BuildConversion(const ::a2l::CompuMethod* cm,
                                   const ::a2l::Module& module);
/// @brief MEASUREMENT → 符号快照
SymbolSnapshot BuildMeasurementSymbol(const ::a2l::Measurement& m,
                                      const ::a2l::Module& module);
/// @brief CHARACTERISTIC → 符号快照
SymbolSnapshot BuildCharacteristicSymbol(const ::a2l::Characteristic& c,
                                         const ::a2l::Module& module);
/// @brief TYPEDEF_STRUCTURE → 结构快照
StructInfoSnapshot BuildStructureInfo(const ::a2l::Structure& st,
                                      const ::a2l::Module& module);
/// @brief INSTANCE → 结构快照
StructInfoSnapshot BuildInstanceInfo(const ::a2l::Instance& in,
                                     const ::a2l::Module& module);
/// @brief TYPEDEF_MEASUREMENT → 标量类型定义快照
TypedefMeasurementSnapshot BuildTypedefMeasurementSnapshot(
    const ::a2l::Measurement& m, const ::a2l::Module& module);
/// @brief TYPEDEF_CHARACTERISTIC → 类型定义快照
TypedefCharacteristicSnapshot BuildTypedefCharacteristicSnapshot(
    const ::a2l::Characteristic& c, const ::a2l::Module& module);
/// @brief XCP DAQ 能力块 → 能力快照
DaqCapsSnapshot BuildDaqCaps(const ::a2l::xcp::Daq& dq);
/// @brief XCP EVENT → 事件通道快照
EventChannelSnapshot BuildEventSnapshot(const ::a2l::xcp::Event& ev);
/// @brief 在 MODULE 中查找 XCP / XCPplus IF_DATA 块
const ::a2l::xcp::XcpDataBlock* FindXcpBlock(const ::a2l::Module& m,
                                             bool want_plus);
/// @brief MEMORY_SEGMENT → 静态地址范围快照
MemorySegmentSnapshot BuildMemorySegmentSnapshot(
    const ::a2l::A2lMemorySegment& segment, const ::a2l::Module& module);
/// @brief XCP / XCPplus IF_DATA 参数差异 → 冲突事实
void DiffIfData(const IfDataXcpSnapshot& plain, const IfDataXcpSnapshot& plus,
                std::vector<XcpPlusConflictSnapshot>* out);

}  // namespace calmcar::xcp::a2l::detail

#endif  // LIBXCP_A2L_SRC_A2L_DTO_MAP_HPP_
