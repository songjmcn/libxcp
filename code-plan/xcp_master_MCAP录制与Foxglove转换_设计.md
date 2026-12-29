# xcp_master DAQ 事件通道 MCAP 录制 + Foxglove 转换工具设计（已批准）

> 本文件是用户批准的实施设计（plan mode 审核通过）。所有实施代理必须完整阅读本文件与仓库根 AGENTS.md 后再动手。
> 硬性约束：C++20；Windows/Linux/macOS；中文 Doxygen 注释（所有新接口/函数/成员/全局变量）+ 代码段中文注释；
> 新文件统一 LF 行尾；编辑既有文件必须保留原行尾（main.cpp、tools/xcp_master/CMakeLists.txt、README.md、README_en.md 为 CRLF；
> 根 CMakeLists.txt、tests/CMakeLists.txt、tools/CMakeLists.txt 为 LF）；不改 thirdparty；不合入 libxcp 主库；
> 并行实施代理只写代码，禁止运行 cmake 构建/测试（由 Lead 统一构建验证，避免构建目录冲突）。

## 1. 目标与成功标准

两个交付物，均**不合入 libxcp 主库**（`libxcp::libxcp` 不产生任何 mcap 依赖）：

**A. 录制功能（tools/xcp_master）**：DAQ 模式下把 event channel 观测数据（一个 event = 一组 A2L 定义的可观测变量）落盘为自描述 `.mcap`，每条样本同时保存 **ECU 内存原始字节(raw) + 换算后物理值 + A2L 内存元数据**（地址/地址扩展/数据类型/布局/换算方法等）。

**B. 解析转换工具（tools/mcap_export，新增独立命令行程序）**：把录制的 MCAP 转成 **Foxglove 可直接识别的 JSON 编码 MCAP**（Foxglove 原生打开 MCAP，支持 Protobuf/JSON/FlatBuffers/OMG IDL 编码，自定义二进制 `xcp-daq-frame` 无法解码）。**输出仅含物理值（精简）**：Foxglove Raw Messages 面板查看、Plot 面板绘制曲线。

已确认的用户决策：
1. 录制内容 = 原始字节 + 物理值 + A2L 内存元数据（三者全要）
2. 录制消息编码 = 紧凑二进制（自定义布局，Schema 用 JSON 描述）
3. 录制控制 = 独立 `record` 命令 + 异步录制线程（有界队列，不阻塞 DAQ 解码）
4. 测试 = 仅单元测试（不跑真实从站集成测试）
5. 转换输出 = **JSON 编码 MCAP，仅物理值（精简）**，不带 raw

成功标准：
- `record start/stop/status` 在 DAQ 运行中可用；`stop`/断连/退出时自动安全收尾
- 录制文件可被 mcap reader 回读，raw/物理值/元数据逐项一致（单元测试验证）
- `xcp_mcap_export <input.mcap> <output.mcap>` 产出的文件：messageEncoding=`json`、schemaEncoding=`jsonschema`，物理值与录制一致、invalid 样本为 null、topic/时间戳/事件元数据保留（单元测试验证）
- MCAP 经 CMake FetchContent 下载集成（非 submodule），固定版本 + 哈希校验
- Windows/Linux/macOS、C++20 可编译；既有测试不回归

## 2. MCAP 上游集成（已取证）

- 库：foxglove/mcap C++ **v2.2.0**（tag `releases/cpp/v2.2.0`，commit `9b4d3e36c7f7742541df33e0cff35c95de6af2a1`），纯头文件，位于仓库 `cpp/mcap/include/mcap/`，仓库根**无 CMakeLists.txt**（FetchContent 只 populate，不触发上游构建）。
- 已验证 tarball 可下载（2,061,689 字节）：
  - URL：`https://github.com/foxglove/mcap/archive/refs/tags/releases/cpp/v2.2.0.tar.gz`
  - SHA256：`68d9b81b1c0454b139d1e7adaa572d415525edc6ee9c57c7bae2dd4eaa4a42b0`
- 定义 `MCAP_COMPRESSION_NO_LZ4` + `MCAP_COMPRESSION_NO_ZSTD` 后**零第三方依赖**；已核对 `writer.inl`/`reader.inl`：两宏同时定义时压缩分支被裁剪、switch 落 `default:` 回退不压缩，安全。录制与转换均采用**不压缩 + 默认 1MiB chunk + 完整 summary/index**。
- 选 URL tarball 而非 GIT_REPOSITORY：本机直连 `git ls-remote github.com` 实测挂起 >60s，HTTPS tarball 下载正常；与根 CMake 的 fmt/glog 先例（URL + URL_HASH + `${LIBXCP_DOWNLOAD_EXTRACT_TIMESTAMP_ARGS}`，CMakeLists.txt:142-146、190-194）一致。离线构建支持 `FETCHCONTENT_SOURCE_DIR_MCAP` 覆盖。

### CMake 改动

**根 `CMakeLists.txt`（LF）**：工具/测试门控附近新增：
```cmake
if(LIBXCP_BUILD_TOOLS OR LIBXCP_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(mcap
    URL https://github.com/foxglove/mcap/archive/refs/tags/releases/cpp/v2.2.0.tar.gz
    URL_HASH SHA256=68d9b81b1c0454b139d1e7adaa572d415525edc6ee9c57c7bae2dd4eaa4a42b0
    ${LIBXCP_DOWNLOAD_EXTRACT_TIMESTAMP_ARGS})
  FetchContent_MakeAvailable(mcap)
  add_library(mcap_headers INTERFACE)
  add_library(mcap::headers ALIAS mcap_headers)
  target_include_directories(mcap_headers INTERFACE ${mcap_SOURCE_DIR}/cpp/mcap/include)
  target_compile_definitions(mcap_headers INTERFACE MCAP_COMPRESSION_NO_LZ4 MCAP_COMPRESSION_NO_ZSTD)
endif()
```
测试默认开、工具默认关，单元测试需要 mcap 头，故门控为两者任一。这只是构建管线；`libxcp` 目标本身不链接 mcap。

**`tools/CMakeLists.txt`（LF，现仅 1 行 add_subdirectory(xcp_master)）**：追加 `add_subdirectory(mcap_export)`。

**`tools/xcp_master/CMakeLists.txt`（CRLF）**：`add_executable(xcp_master main.cpp mcap_recorder.cpp)`；链接增加 `mcap::headers`（PRIVATE）。

**`tools/mcap_export/CMakeLists.txt`（新建，LF）**：`add_executable(xcp_mcap_export main.cpp mcap_json_convert.cpp)`；cxx_std_20 PRIVATE；include `${PROJECT_SOURCE_DIR}`、`${PROJECT_SOURCE_DIR}/include`、`${PROJECT_SOURCE_DIR}/include/vendor/nlohmann_json`（已确认存在）；链接 `libxcp::libxcp mcap::headers`；MSVC `/utf-8`；`libxcp_configure_program_logging(xcp_mcap_export)`（与 xcp_master 先例一致）。

**`tests/CMakeLists.txt`（LF）**：仿照 `XcpMasterSymbolPolicyTest`（tests/CMakeLists.txt:474-500）新增两个目标，均在 `if(LIBXCP_BUILD_TESTS)` 内、不依赖 `LIBXCP_BUILD_TOOLS`：
- `XcpMasterMcapRecorderTest`：`xcp_master_mcap_recorder_test.cpp` + `${PROJECT_SOURCE_DIR}/tools/xcp_master/mcap_recorder.cpp`
- `XcpMcapExportTest`：`xcp_mcap_export_test.cpp` + `${PROJECT_SOURCE_DIR}/tools/mcap_export/mcap_json_convert.cpp` + `${PROJECT_SOURCE_DIR}/tools/xcp_master/mcap_recorder.cpp`（用于生成输入文件）
- 两者 include：`${PROJECT_SOURCE_DIR}`、`include`、`include/vendor/nlohmann_json`；链接 `libxcp::libxcp libxcp::a2l mcap::headers GTest::gtest libxcp_test_main Threads::Threads`；`gtest_discover_tests(... DISCOVERY_TIMEOUT 60)`

## 3. 共享编解码器 + 录制器（tools/xcp_master/）

新文件一律 **LF**（与 symbol_policy.hpp、connection_controller.hpp、tui_model.hpp 及多数 tests/*.cpp 一致）；所有新接口/成员/代码段加中文 Doxygen 注释。

### 3.1 `xcp_daq_frame_codec.hpp`（新建，header-only，录制/转换/测试共用）

- `std::vector<std::byte> EncodeXcpDaqFrame(const MeasurementFrame& frame)`：按 §4.3 布局序列化。
- `bool DecodeXcpDaqFrame(const std::byte* data, std::size_t size, const std::vector<std::string>& variable_names, MeasurementFrame& out, std::string& error)`：按布局反序列化；`variable_names` 来自 Schema 的变量顺序；长度/计数/tag 非法时返回 false 并填 error（fail-closed，不越界读）。
- 仅依赖 `libxcp/measurement/measurement_sample.hpp`（header-only 类型）+ 标准库。

### 3.2 `mcap_recorder.hpp`（公开接口，pimpl，不暴露 mcap 头）

```cpp
namespace calmcar::xcp::tools {

/// 单个变量的 A2L 内存元数据（main.cpp 从 SymbolInfo 解析填充，录制器不依赖 a2l 库）
struct RecordedVariableMeta {
    std::string name;              ///< 规范名 module::name
    std::string module_name;
    std::string description;
    std::uint64_t address;         ///< ECU_ADDRESS 原值（不乘 AG）
    std::uint8_t address_extension;
    std::string data_type;         ///< AsamDataTypeName() 文本
    std::uint8_t element_size_bytes;
    std::vector<std::uint64_t> dimensions;  ///< 空=标量
    std::string byte_order;        ///< "MsbFirst"/"MsbLast"
    std::string array_order;
    std::uint64_t bit_mask;
    std::optional<std::uint32_t> daq_bit_offset;
    std::string conversion_json;   ///< ConversionInfo 的 JSON 文本
    std::string ref_memory_segment;
    std::string memory_segment_json; ///< MemorySegmentInfo 的 JSON 文本（可空）
    bool have_limit; double lower_limit; double upper_limit;
    std::uint16_t event_channel;
};

/// 录制描述：record start 时在命令线程一次性构建
struct RecorderDescription {
    std::unordered_map<std::string, RecordedVariableMeta> variables; ///< 规范名→元数据
    std::string endpoint;          ///< CurrentEndpointDescription()
    std::string a2l_path;
    std::string session_json;      ///< max_dto/AG/byte_order/runtime profile 事实 JSON
    std::string a2l_attachment;    ///< A2L 文件原始文本（读失败则空，跳过附件）
};

struct RecorderStats {
    std::uint64_t frames_written = 0;
    std::uint64_t frames_dropped = 0;   ///< 队列满丢弃计数
    std::uint64_t channels_created = 0;
    std::string last_error;             ///< 写盘错误（空=正常）
};

class McapRecorder {
public:
    explicit McapRecorder(std::size_t queue_capacity = 4096);
    ~McapRecorder();
    /// 打开文件并启动录制线程；文件已存在/目录无效/打开失败返回 false 并填 error
    bool Open(const std::string& path, const RecorderDescription& desc, std::string& error);
    /// 非阻塞入队（DAQ worker 线程调用）；未运行则忽略；队满丢最旧并计数
    void Push(const calmcar::xcp::MeasurementFrame& frame);
    /// 停线程、排空队列、关闭文件（写 summary/footer）；幂等
    RecorderStats Stop();
    bool Running() const;
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};
}
```

### 3.3 `mcap_recorder.cpp`（唯一 `MCAP_IMPLEMENTATION` TU）

- `#define MCAP_IMPLEMENTATION` + `#include <mcap/mcap.hpp>`（宏由 mcap::headers 传播）；序列化调 `EncodeXcpDaqFrame`。
- **Open**：`std::filesystem::exists(path)` 为真 → 拒绝（fail-closed，不覆盖）；`McapWriter::open(path, options)`：`profile="xcp"`、`compression=None`、其余默认（chunk 1MiB、summary/message index/chunk index/statistics 开、`enableDataCRC=true`）。随后写：
  - `Metadata`（name=`xcp_master.recording`）：JSON {tool:"xcp_master", created_utc, endpoint, mode:"daq", a2l_path, session:session_json, watched:[规范名]}
  - `Attachment`（name=A2L 文件名，mediaType="text/plain"，data=a2l_attachment 字节）——仅当非空
  - 启动录制线程。
- **Push**：`running_==false` 直接返回；互斥锁保护 `std::deque<MeasurementFrame>`，容量满 `pop_front()` + `++dropped`；`push_back(frame)`（深拷贝含 raw）；notify。
- **录制线程**：取帧 → 按 `(daq_list, odt)` 查 channel；**首帧惰性注册**：用帧内 samples 顺序（=ODT entry 顺序，DAQ 运行期布局不可变，Add/Remove 已被 main.cpp:3558/3612 拒绝）+ variables 映射生成 Schema/Channel（§4）→ `EncodeXcpDaqFrame` → `writer.write(Message)`。写失败：置 `last_error`、`running_=false`、`writer.terminate()`（错误路径截断不写 footer），线程退出等待 Stop 回收。
- **Stop**：`running_=false` → notify → join（退出前排空队列剩余帧）→ `writer.close()` → 返回统计。析构兜底调 Stop。
- 时间戳：`Message.logTime = publishTime = Push 时刻系统时钟 ns`（主机接收墙钟）；XCP 单调时间戳在消息体内。`sequence` 每 channel 独立递增。

### 3.4 与 main.cpp 的挂接（线程安全）

- 新成员：`std::shared_ptr<McapRecorder> recorder_;` + `std::mutex recorder_mutex_;`
- `StartDaqWatch` 回调（main.cpp:4740-4741）改为：
  ```cpp
  controller_->Session().Start([this](const MeasurementFrame& frame) {
      EnqueueFrame(frame);
      std::shared_ptr<McapRecorder> rec;
      { std::lock_guard lock(recorder_mutex_); rec = recorder_; }
      if (rec) rec->Push(frame);
  });
  ```
  录制器**不共用** UI 的 256 帧有损队列，独立队列独立计数。
- `StopWatch` daq 分支（main.cpp:4841-4859）与析构（~CliApp→StopWatch，main.cpp:634-637）：锁内取走并 reset `recorder_`，锁外 `Stop()` 并 Say 统计。disconnect/reconnect 已调 StopWatch（main.cpp:3195/3211/3289），自动覆盖。
- 竞态：worker 持 shared_ptr 副本，Stop 后迟到 Push 因 `running_==false` 忽略，无悬垂。

## 4. 录制 MCAP 文件内容设计

### 4.1 Channel 粒度（每 ODT 一个 channel，按 event 归组）

一个 event channel 可含多个 DAQ list/ODT，DTO 按 ODT 到达，每个 ODT 变量集合与顺序固定：
- **topic**：`event/<通道号>/daq/<daq_list>/odt/<odt>`（如 `event/3/daq/0/odt/1`）
- **messageEncoding**：`xcp-daq-frame`
- **Channel.metadata**：`event_channel`、`event_name`、`event_short_name`、`time_cycle`、`time_unit`、`event_type`、`max_daq_list`（来自 `events_`，EventChannelInfo，daq_layout.hpp:75-92）、`daq_list`、`odt`
- 同一 event 的 ODT channel 共享 topic 前缀与 event 元数据；从未触发的 ODT 不产生 channel。

### 4.2 Schema（每 channel 一个，encoding=`json`）

Schema.data 为 JSON 文档（自描述、可离线重新换算）：
```json
{
  "encoding": "xcp-daq-frame/1",
  "layout": "<§4.3 布局的字段级描述>",
  "variables": [ {
      "name": "...", "module": "...", "description": "...",
      "address": 1234, "address_extension": 0,
      "data_type": "ULONG", "element_size_bytes": 4,
      "dimensions": [], "byte_order": "MsbLast", "array_order": "RowMajor",
      "bit_mask": 0, "daq_bit_offset": null,
      "conversion": { "compu_method": "...", "unit": "...", "kind": "Linear", "coefficients": {...}, "limits": [...] },
      "ref_memory_segment": "...", "memory_segment": { "name","address","size","address_extension","pages"... },
      "have_limit": false, "lower_limit": 0, "upper_limit": 0,
      "event_channel": 3
  } ]
}
```
元数据来源：`database_.Find(name)` → `SymbolInfo`（a2l_types.hpp:207-248，含 conversion/memory_segment/dimensions 全部所需字段）；`AsamDataTypeName()`（symbol_display.hpp:26）转类型文本；ConversionInfo/MemorySegmentInfo 用 vendor nlohmann/json 序列化填入 `RecordedVariableMeta`。变量顺序 = 该 ODT 首帧 samples 顺序。**`variables[].name` 的顺序即解码键序，转换工具依赖它。**

### 4.3 消息体二进制布局 v1（小端，`xcp-daq-frame/1`）

```
帧头：
  u16 daq_list
  u8  odt
  u8  frame_flags        // bit0=timestamp_valid, bit1=counter_present
  u64 timestamp_ns       // MeasurementFrame.timestamp（回卷安全单调 ns）
  u64 timestamp_raw
  u8  timestamp_source   // 0=None 1=Dto 2=Reconstructed
  u8  counter            // 仅 frame_flags.bit1 时存在
  u8  counter_lost_before
  u16 sample_index       // packed 模式帧内序号
  u16 sample_count       // packed 模式 DTO 样本总数
  u16 variable_count     // 本消息样本数（=schema variables 数，校验用）
每变量（顺序与 schema 一致）：
  u8  sample_flags       // bit0=valid, bit1=is_array, bit2=has_error
  u16 raw_size + raw 字节（ECU 内存原始字节，数组为整数组；invalid 也保留）
  若 valid：
    若 is_array：u16 element_count + 逐元素 PhysicalValue
    否则：PhysicalValue
  若 has_error：u16 len + error UTF-8 字节
PhysicalValue：
  u8 tag（0=int64, 1=uint64, 2=double, 3=bool, 4=string）
  载荷：i64/u64/f64 各 8 字节；bool 1 字节；string=u16 len+字节
```
与 `MeasurementFrame`/`MeasurementSample`（include/libxcp/measurement/measurement_sample.hpp）字段一一对应，无信息丢失。

## 5. 录制命令设计（main.cpp）

分发处（main.cpp:3313-3379 区域）新增 `record` 分支：
- `record start <path>`：前置 `options_.mode=="daq"` 且 `daq_running_`，否则拒绝；已在录制 → 拒绝。命令线程构建 `RecorderDescription`：锁内拷贝 `watched_` → 逐个 `database_.Find` + `ResolveDaqEventCandidate` + 匹配 `events_` 填元数据；`CurrentEndpointDescription()`（main.cpp:3148）；session/profile 事实 JSON；读 `options_.a2l_path`（cli_options.hpp:27）作附件（读失败则空并提示）。Open 失败 → Say 错误；成功 → Say "录制已开始: <path>"
- `record stop`：未在录制 → 提示；否则 Stop 并 Say 统计（写入/丢弃/channel 数/错误）
- `record status`：Say 录制态、路径、实时统计
- `PrintHelp`（main.cpp:3383-3406）与 README 增加 record 说明
- 路径原样使用（相对 cwd）；不自动建目录、不补扩展名、不覆盖已有文件

## 6. 转换工具 xcp_mcap_export（tools/mcap_export/，新建）

### 6.1 结构

- `mcap_json_convert.hpp/.cpp`：核心可测函数
  ```cpp
  namespace calmcar::xcp::tools {
  /// 把 xcp-daq-frame 录制 MCAP 转为 Foxglove 可识别的 JSON 编码 MCAP（仅物理值）
  bool ConvertXcpMcapToJson(const std::string& input_path,
                            const std::string& output_path, std::string& error);
  }
  ```
- `main.cpp`：薄 CLI 包装 `xcp_mcap_export <input.mcap> <output.mcap>`；参数缺失/转换失败 → stderr 中文提示 + 退出码 1；成功退出码 0。
- 依赖：mcap::headers（reader+writer，`MCAP_IMPLEMENTATION` 定义在 mcap_json_convert.cpp）+ vendor nlohmann/json + `tools/xcp_master/xcp_daq_frame_codec.hpp`（经 `${PROJECT_SOURCE_DIR}` include）；不依赖 FTXUI/a2l。

### 6.2 转换规则

1. reader 打开输入；校验 magic；输出文件已存在 → 拒绝（fail-closed）。
2. 逐 channel：仅处理 `messageEncoding=="xcp-daq-frame"` 的 channel；解析其 Schema JSON 取 `variables[].name` 顺序与元数据（unit/description）。无任何 xcp channel → 报错退出。
3. 输出 writer：`profile="xcp"`、不压缩、默认 chunk/summary/index。为每个输入 channel 建输出 channel：**topic 不变**、**messageEncoding=`json`**、**schemaEncoding=`jsonschema`**、Channel.metadata 原样复制（event 信息保留）。
4. 输出 Schema（JSON Schema）：`{"type":"object","properties":{<变量名>:{"type":"<单一类型>","title":"<规范名>","description":"<description> [unit]"}},"required":[<变量名>...]}`。**type 必须为单一字符串**（Foxglove jsonschema→datatype 不接受联合类型数组，见附录 C）：按变量元数据推断——数组变量 `"array"`（附 `items.type` 按元素元数据推断的单一类型）；`conversion.kind=="tabverb"`（大小写不敏感）或 `data_type=="STRING"` → `"string"`；`data_type=="BOOLEAN"` → `"boolean"`；其余（含缺失/未知/数值整型/浮点）→ `"number"`。不声明 `integer`（Foxglove 映射为 32 位整数会截断 64 位物理值）与 `null`（invalid 样本运行时仍输出 null，Foxglove 容忍，Plot 断点不变）。
5. 逐消息：`DecodeXcpDaqFrame`（变量名取自 Schema）→ 生成**扁平 JSON 对象** `{<变量名>: 物理值}`：
   - 标量：int64/uint64/double → number，bool → true/false，string → 字符串
   - 数组：JSON 数组（逐元素同上）
   - **invalid 样本 → null**（不输出陈旧值，Plot 曲线正确断点）
   - 不输出 raw/error/帧头字段（精简决策）；daq_list/odt/event 信息已在 topic 与 channel metadata
   - `logTime/publishTime/sequence` 原样保留（Foxglove 时间轴与录制一致）
   - 解码失败 → 报错退出（指出 channel/消息序号），不产出半截文件（terminate）
6. 输入中的 `Metadata`（xcp_master.recording）与 `Attachment`（A2L 快照）**原样复制**到输出（保留溯源）。
7. close 写 summary/footer；stderr 输出统计（channel 数/消息数）。

### 6.3 Foxglove 使用方式（写入 README）

- 直接打开输出 `.mcap`；Raw Messages 面板看 JSON；Plot 面板添加消息路径如 `/event/3/daq/0/odt/1.<变量名>` 绘制物理值曲线。
- 已知限制：JS Number 精度 2^53，超大 uint64 物理值在 Foxglove 中可能丢精度（文档注明）；变量名为规范名 `module::name`（JSON 键合法，Plot 路径按 `.` 分隔不受 `::` 影响）。

## 7. 边界与失败模式

| 场景 | 行为 |
|---|---|
| 非 DAQ 运行 / poll 模式 record start | 拒绝并提示 |
| 重复 start / 未录制时 stop | 提示，不崩溃 |
| 目标文件已存在（录制/转换同规则） | 拒绝（fail-closed） |
| 目录不存在/无写权限 | Open 失败，报错 |
| 磁盘慢队列满 | 丢最旧帧 + frames_dropped 计数（文档明示有损） |
| 录制写盘错误 | 停止接收、terminate 截断、status/stop 报 last_error |
| stop/disconnect/reconnect/quit | StopWatch/析构自动收尾，正常写 footer |
| invalid 样本 | 录制保留 raw+error；转换输出 null |
| 数组/字符串物理值 | 按 §4.3 编码；转换为 JSON 数组/字符串 |
| Stop 后迟到 Push | running_=false 忽略，无竞态 |
| A2L 读取失败 | 跳过附件，metadata 注明 |
| 转换输入非 MCAP/无 xcp channel/消息截断 | 报错退出码 1，不产出半截文件 |

## 8. 测试方案（仅单元测试，release 跑）

**`tests/xcp_master_mcap_recorder_test.cpp`**（LF；测试 TU 自行 `#define MCAP_IMPLEMENTATION` 引 mcap reader，独立 exe 不冲突）：
1. 编解码往返：EncodeXcpDaqFrame→DecodeXcpDaqFrame 全类型（标量/数组/字符串/bool/invalid+error/counter 有无/timestamp_valid 真假）逐字段一致；截断/非法 tag 输入 Decode 返回 false
2. 录制往返：Open/Push/Stop → reader 回读 channel topic/metadata、schema JSON 元数据（地址/扩展/类型/换算）、逐消息解码比对 raw 与物理值、sequence 递增
3. 多 event/多 ODT → 各自独立 channel 与 schema
4. 队列丢帧：小容量（构造参数 4）快速 Push N 帧 → written+dropped==N 且 dropped>0
5. 生命周期：Open 前 Push 忽略；Stop 幂等；未 Open Stop 安全；Stop 后 Push 忽略
6. 失败路径：已存在文件拒绝；无效目录 Open 失败填 error
7. 附件与元数据：A2L 附件字节一致；metadata JSON 字段齐全；附件空时不写 Attachment

**`tests/xcp_mcap_export_test.cpp`**（LF）：用 McapRecorder 生成输入 → `ConvertXcpMcapToJson` → reader 回读输出：
1. messageEncoding=json、schemaEncoding=jsonschema、topic/metadata/logTime/sequence 保留
2. JSON 物理值与输入帧一致（标量/数组/字符串/bool）；invalid→null
3. Metadata/Attachment 原样复制
4. 失败路径：输入不存在/非 MCAP/无 xcp channel/输出已存在 → false+error；截断消息 → false 且输出不产出有效文件
5. **Schema 单一类型推断**（附录 C）：每 property/items 的 type 为单一字符串（number/boolean/string/array），不含联合数组/null；覆盖 STRING/BOOLEAN 大小写不敏感、tabverb 优先于 data_type、缺失/未知 data_type 回退 number、u64 2^32 标量物理值不截断（ConvertOutputJsonSchemaStructure + ConvertTextualJsonSchemaTypes）

构建执行（按 AGENTS.md，先 clean）：
```bash
cmake --build cmake-build-release --target clean
cmake -B cmake-build-release -S . -DCMAKE_BUILD_TYPE=Release -DLIBXCP_BUILD_TOOLS=ON
cmake --build cmake-build-release -j 4
ctest --test-dir cmake-build-release -R "XcpMasterMcapRecorderTest|XcpMcapExportTest" --output-on-failure
```
另跑受影响既有测试（XcpMasterSymbolPolicyTest、measurement 相关）确认无回归；不跑 install/Debug 下测试。

## 9. 文档与交付

- `tools/xcp_master/README.md` / `README_en.md`（CRLF）：record 命令、录制文件格式概要、有损队列说明、离线构建 `FETCHCONTENT_SOURCE_DIR_MCAP`、指向转换工具
- `tools/mcap_export/README.md`（新建，LF）：用法、Foxglove 打开/Plot 路径示例、精度限制
- `code-plan/xcp_master_MCAP录制与Foxglove转换.md`：修改内容 + 测试结果（AGENTS.md 要求）
- 行尾纪律：main.cpp/tools/xcp_master CMake/README 为 CRLF；根 CMake/tests CMake/tools/CMakeLists 为 LF；编辑保留原行尾；新文件统一 LF；改后 `git diff --numstat` 核对无整文件增删

## 10. 假设与后续扩展（不在本次范围）

- 不压缩（零依赖）；后续如需 LZ4/Zstd，去掉对应宏并 FetchContent 引入即可，文件格式不变
- 转换输出仅物理值（用户已选精简）；raw/元数据仍在录制原件中，需要时可另行扩展转换模式
- 不做 Protobuf/FlatBuffers 输出、不做 Foxglove 扩展插件
- 不做录制中变更观测集（DAQ 运行期本就禁止 Add/Remove）
- 不改动 thirdparty（mcap 经 FetchContent 下载到构建目录，不入库、不修改）

## 附录：关键既有代码锚点（实施前必须 read 确认，禁止凭记忆编码）

- `include/libxcp/measurement/measurement_sample.hpp`：MeasurementSample{name, timestamp(chrono::ns), value(MeasurementValue), raw(Bytes), valid, error, is_array, elements}；MeasurementFrame{daq_list u16, odt u8, timestamp ns, timestamp_raw u64, timestamp_valid, counter optional<u8>, counter_lost_before u8, sample_index u16, sample_count u16, timestamp_source enum None/Dto/Reconstructed, samples}
- `include/libxcp/measurement/measurement_types.hpp`：MeasurementValue = variant<int64_t,uint64_t,double,string,bool>
- `thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/a2l_types.hpp:207-248`：SymbolInfo（module_name/name/description/data_type/xcp_address/address_extension/element_size_bytes/dimensions/array_order/byte_order/daq_bit_offset/bit_mask/conversion/ref_memory_segment/memory_segment/have_limit/lower_limit/upper_limit/daq_event_*）；:150-204 ConversionInfo/ConversionKind/LinearCoefficients/RatFuncCoefficients/ConversionTableEntry；:126-137 MemorySegmentInfo
- `thirdparty/a2l-sdk/a2lbridge/include/libxcp/a2l/daq_layout.hpp:75-92`：EventChannelInfo{name, short_name, channel_number, type, max_daq_list, cycle_time_us, time_cycle, time_unit, priority, consistency, daq_list_numbers, has_consistency}
- `tools/xcp_master/symbol_display.hpp:26`：AsamDataTypeName(AsamDataType)
- `tools/xcp_master/main.cpp`（CRLF）：命令分发 :3297-3380；PrintHelp :3383-3406；Add/Remove DAQ 运行期拒绝 :3558/:3612；StartDaqWatch :4570-4754（回调 :4740-4741）；EnqueueFrame :4756-4762；StopWatch :4841-4868；成员区 :4921-4959；~CliApp :634-637；CurrentEndpointDescription :3148；events_ 填充 :5262-5272；options_.a2l_path（cli_options.hpp:27）
- `tools/xcp_master/symbol_policy.hpp`：ResolveDaqEventCandidate(symbol)→DaqEventCandidate{channels,source,error}
- vendor nlohmann/json：`include/vendor/nlohmann_json/nlohmann/json.hpp`（已确认目录存在）
- mcap API（v2.2.0，FetchContent 后可读 `${mcap_SOURCE_DIR}/cpp/mcap/include/mcap/`）：McapWriter::open(filename, McapWriterOptions{profile})/addSchema(Schema&)/addChannel(Channel&)/write(Message)/write(Metadata)/write(Attachment)/close()/terminate()；Schema{id,name,encoding,ByteArray data}；Channel{id,topic,messageEncoding,schemaId,KeyValueMap metadata}；Message{channelId,sequence,logTime,publishTime,dataSize,const std::byte* data}；reader 用 LinearMessageReader 或 McapReader（实施时读 reader.hpp 确认）

## 附录 B：Lead 实施裁决记录（build-verify 阶段）

1. **MCAP_IMPLEMENTATION 双实现 TU 链接阻断**（cmake/recorder/tests 三代理一致上报）：
   上游 v2.2.0 的 .inl 定义非 inline，每个 exe 必须恰好一个 `MCAP_IMPLEMENTATION` TU。
   裁决：mcap_recorder.cpp 以 `XCP_MCAP_RECORDER_NO_MCAP_IMPL` 守卫自身实现宏（recorder 代理已实现）；
   tests/CMakeLists.txt 对编入测试目标的 mcap_recorder.cpp 设
   `set_source_files_properties(... COMPILE_DEFINITIONS XCP_MCAP_RECORDER_NO_MCAP_IMPL)`
   （目录作用域，不影响 xcp_master 工具目标）；录制测试 TU 自带实现、转换测试由
   mcap_json_convert.cpp 提供实现。另对两个测试目标加 `MCAP_PUBLIC=`（空）中和
   Windows dllimport（静态链接 mcap 的官方用法）。
2. **§4.1 Channel.metadata 事件字段缺口**（设计 §3.2 接口未携带 EventChannelInfo，
   属设计内部不一致，按 §4.1 意图补齐，非设计变更）：
   - mcap_recorder.hpp 新增 `RecordedEventMeta{name,short_name,type,max_daq_list,time_cycle,time_unit}`
     （原始码，不换算）与 `RecorderDescription.events`（通道号→元数据，可选）。
   - RegisterChannel 在 events 命中时补写 event_name/event_short_name/event_type/
     time_cycle/time_unit/max_daq_list；缺失时保持可推导子集（向后兼容）。
   - main.cpp RecordStart 从 `events_`（DaqEventExpectation，
     include/libxcp/measurement/measurement_runtime_profile.hpp:21-29）填充。
   - 录制测试 RecordReadBackFullFidelity 提供 events 并断言全部 9 个 metadata 键。
3. main.cpp 集成代理新增 `recorder_path_`/`recorder_pushed_` 成员（status 需路径+实时计数，
   §3.2 接口无 live getter）：接受，属 main 侧实现细节，未改录制器公开接口。
4. conversion_json/memory_segment_json 内部 JSON 形状由 main.cpp 集成代理自定
   （unit 在 conversion 顶层）；转换代理已按 conversion.unit 读取，测试代理已核对一致：接受。
5. **terminate 截断语义的测试断言修正**（构建验证阶段实测发现，产品代码不改）：
   mcap v2.2.0 `McapWriter::terminate()` 丢弃未落盘的 chunk 缓冲（writer.inl:499），
   坏消息用例的输出仅剩 magic+Header 共 42 字节；而 `McapReader::open` 要求文件
   ≥ MinHeaderLength(25)+FooterLength(37)=62 字节（reader.inl:306、internal.hpp:13-23），
   故 open 直接返回 FileTooSmall。设计 §7 的不变量是「截断非有效文件（无 summary/footer）」，
   并非「open 必须成功」。修正 ConvertBadMessageTerminatesOutput 与
   ConvertTruncatedInputFailsClosed 的防御分支：open 成功则断言无 summary/footer，
   open 失败则断言错误码恰为 FileTooSmall。录制侧 MissingVariableMetaFailsClosed
   不受影响（Open 时直写 Metadata/Attachment，文件已 ≥62 字节）。

## 附录 C：Foxglove 单一 JSON 类型修复（Unsupported type 根因与裁决）

**现象**：`xcp_mcap_export` 转换后的 MCAP 在 Foxglove 打开报
`Unsupported type: ["number","integer","boolean","string","array","null"]`。

**根因**：原 §6.2 第 4 条把每变量 property/items 的 `type` 写成 JSON Schema
联合类型数组。这是合法 JSON Schema，但 Foxglove 的 jsonschema→datatype
转换器只接受**单一字符串 type**，遇数组直接抛 Unsupported type。属设计缺陷
（原条款即如此规定），非实现笔误。录制原件用自定义二进制编码
`xcp-daq-frame`，Foxglove 本就不直接解码，无需改动。

**裁决（修订 §6.2 第 4 条）**：转换器 `tools/mcap_export/mcap_json_convert.cpp`
新增 `InferJsonType(meta)` 纯函数，按以下优先级返回单一字符串：

| 条件 | type | 依据 |
|---|---|---|
| `is_array`（dimensions 非空） | `"array"`（items 再按元素推断） | 数组变量 |
| `conversion.kind=="tabverb"`（大小写不敏感） | `"string"` | TabVerb 文本表输出 string（compu_method_eval.cpp TableForward） |
| `data_type=="STRING"`（大小写不敏感） | `"string"` | STRING 测量物理值为 string |
| `data_type=="BOOLEAN"`（大小写不敏感） | `"boolean"` | 防御分支；实际 DAQ 准入拒绝 Boolean（element_size_bytes==0），测试手工构造需正确 schema |
| 其余（含缺失/未知/数值整型/浮点） | `"number"` | 统一 float64 |

**关键决策与理由**：
- **不用 `integer`**：Foxglove 把 integer 映射为 int32/uint32，会截断 64 位
  整型物理值（int64/uint64 全字精度是录制侧刻意保留的，EvaluateToPhysical
  对 64 位 Identical/None 直接返回整型不经 double）。统一 `number`→float64，
  与 README 已声明的 JS Number 2^53 精度限制一致，不引入新精度承诺。
- **移除 `null`**：invalid 样本运行时仍输出 null（SampleToJson 不改），但
  schema 不声明 null。Foxglove 按 schema 建 datatype，运行时 null 被容忍，
  Plot 断点行为不变。联合数组里的 null 正是报错源之一。
- **缺失 data_type 必须回退 number**：多个失败/跳过用例用最小 Schema
  `{"variables":[{"name":"x"}]}`（无 data_type），推断对缺失/空值确定回退
  number，否则这些用例全崩。
- **大小写不敏感**：生产端 ConversionKindName 返回首字母大写 `"TabVerb"`，
  测试 MakeMeta 用小写 `"identical"`；AsamDataTypeName 返回大写
  `"STRING"`/`"BOOLEAN"`。kind/data_type 比较均经 ToAsciiLower 归一化。
- **类型按 A2L 元数据推断，不按运行时值**：Schema 描述变量声明类型，
  消息体仍按实际物理值变体输出（string 样本即使元数据为数值也输出字符串，
  Foxglove 运行时容忍）。测试夹具须使元数据与样本类型一致。

**实现锚点**：VariableSchemaMeta 增 data_type/conversion_kind；
ParseInputSchema 增读两可选字段（缺失留空，非字符串宽松处理不新增拒绝路径）；
ToAsciiLower + InferJsonType；BuildOutputSchema 每 property/items 写单一
type，删除 type_set 联合数组。公开接口 ConvertXcpMcapToJson 签名不变；
录制器/codec/thirdparty/libxcp 主库/CMake 集成方式均不改。

**测试**：ConvertOutputJsonSchemaStructure 改单一类型断言（删 kTypeSet）；
新增 ConvertTextualJsonSchemaTypes 覆盖各推断分支。实测 32/32 通过
（录制 18 + 转换 14），全量回归 1580 用例 0 失败。详见实施记录 §6。
