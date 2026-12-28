# xcp_mcap_export —— MCAP → Foxglove JSON 转换工具

`xcp_mcap_export` 是一个独立的 C++20 命令行工具，面向 Windows、Linux 与 macOS。它把 `xcp_master` 的 `record` 命令录制的 MCAP（自定义二进制编码 `xcp-daq-frame`）转换为 **Foxglove 可直接识别的 JSON 编码 MCAP**。输出仅含物理值（精简）：raw 字节、样本错误文本与帧头字段不进入输出，它们仍完整保留在录制原件中。

> 录制命令与录制文件格式见 [tools/xcp_master/README.md](../xcp_master/README.md)；实施设计见 `code-plan/xcp_master_MCAP录制与Foxglove转换_设计.md`。

## 构建

随工具开关一起构建（`LIBXCP_BUILD_TOOLS` 默认 OFF）：

```powershell
cmake -S . -B build -DLIBXCP_BUILD_TOOLS=ON
cmake --build build --config Release --target xcp_mcap_export
```

mcap C++ v2.2.0 经根 CMake 的 FetchContent（URL tarball + SHA256 校验）拉取：纯头文件、非 submodule、不存放在 `thirdparty/`；定义 `MCAP_COMPRESSION_NO_LZ4` / `MCAP_COMPRESSION_NO_ZSTD` 后零第三方依赖。离线构建时，把 CMake 标准变量 `FETCHCONTENT_SOURCE_DIR_MCAP` 设为一份本地解压的 mcap 源码目录（需含 `cpp/mcap/include`）。本工具依赖 libxcp 主库（measurement 类型）、mcap 纯头与 vendor nlohmann/json，不依赖 FTXUI/a2l；`libxcp` 主库本身不链接 mcap。

## 用法

```text
xcp_mcap_export <input.mcap> <output.mcap>
```

- 恰好两个位置参数：输入为 `xcp_master` 的录制产物，输出为 Foxglove 可打开的 JSON 编码 MCAP。参数缺失/多余 → stderr 打印用法，退出码 1。
- 路径相对当前工作目录原样使用；**输出文件已存在时拒绝覆盖**（fail-closed）。
- 成功退出码 0，并向 stderr 输出统计（channel 数/消息数/metadata 数/attachment 数）；转换失败 → stderr 中文错误原因，退出码 1。

示例：

```powershell
xcp_mcap_export recording.mcap recording_foxglove.mcap
```

## 转换规则

- 仅处理 `messageEncoding == "xcp-daq-frame"` 的 channel；输入中没有任何 xcp channel 时报错退出。
- 输出 topic 与 Channel.metadata 不变（event/DAQ list/ODT 信息保留），`messageEncoding=json`、Schema `encoding=jsonschema`（扁平物理值对象的 JSON Schema）。
- 每条消息解码为扁平 JSON 对象 `{<变量名>: 物理值}`：标量为 number/boolean/string，数组为 JSON 数组；**invalid 样本输出 null**（不输出陈旧值，Plot 曲线正确断点）。变量名为规范名 `module::name`。
- 输出 JSON Schema 中每个属性与数组 `items` 的 `type` 都是**单一字符串**（Foxglove 的 jsonschema→datatype 只接受这种形态，不再使用联合类型数组）。类型按 A2L 元数据推断，不按运行时物理值猜测：
  - 数组变量（`is_array`）→ `"array"`，`items.type` 按元素推断；
  - `conversion.kind == "tabverb"` 或 `data_type == "STRING"`（均大小写不敏感；`TabVerb` 优先于 `BOOLEAN`）→ `"string"`；
  - `data_type == "BOOLEAN"`（大小写不敏感）→ `"boolean"`；
  - 其余（数值、缺失或未知的 `data_type`）→ `"number"`。
  - 不推断 `integer`：Foxglove 会把 integer 映射为 int32/uint32，截断 64 位物理值；统一 `number` 对应 float64，仍受下文 JS Number 精度限制。
  - Schema 不声明 `null`：invalid 运行时仍输出 `null`，Foxglove 容忍；未改 `SampleToJson`。
- `logTime`/`publishTime`/`sequence` 原样保留，Foxglove 时间轴与录制一致。
- 输入中的 `Metadata`（`xcp_master.recording`）与 `Attachment`（A2L 快照）原样复制到输出，保留溯源。
- 任一失败（输入非 MCAP/无 xcp channel/消息截断/解码失败/写盘失败）→ 报错退出码 1，输出 writer 截断收尾，**不产出带 footer 的半截有效文件**。

## 在 Foxglove 中打开

1. 直接打开转换输出的 `.mcap`（Foxglove 桌面版或 web 版：打开本地文件/拖入文件）。Foxglove 原生支持 JSON 编码 MCAP，无需插件。
2. **Raw Messages** 面板：选择 topic（如 `event/3/daq/0/odt/1`）查看逐帧 JSON 物理值。
3. **Plot** 面板：添加消息路径绘制物理值曲线。输出为扁平 JSON 对象 `{<变量名>: 物理值}`，路径格式为 `/event/<通道号>/daq/<daq_list>/odt/<odt>.<变量名>`，例如：

```text
/event/3/daq/0/odt/1.demo::meas_fast
```

数组变量可按元素下标路径绘制单个元素（如 `/event/3/daq/0/odt/1.demo::arr[0]`）。变量名中的 `::` 不影响 Plot 路径解析（路径按 `.` 分隔）。

## 已知限制

- **JS Number 精度（2^53）**：Foxglove 基于 JavaScript，Number 只能精确表示绝对值不超过 2^53 的整数。超大 int64/uint64 物理值在 Foxglove 中显示/绘图可能丢失精度；需要精确值时请回读录制原件（raw 字节与完整物理值仍在其中）。转换器自身的 JSON 输出仍保留整数精度，丢精度发生在 Foxglove 运行时的 JS Number 表示。
- Schema 的 `type` 按 A2L 元数据（及 `conversion.kind`）推断，不按运行时物理值修正：例如 metadata 为数值类型的变量若换算出字符串，建议检查 A2L 的 `data_type`/换算类型；invalid 样本输出 `null` 不受 Schema 未声明 `null` 的影响。
- 输出仅物理值：raw 字节、样本错误文本、帧头字段（时间戳原始值/计数器等）不在输出中；如有需要可另行扩展转换模式（不在本次范围）。
- 不压缩（与录制一致，零第三方依赖）；不做 Protobuf/FlatBuffers 输出，也不做 Foxglove 扩展插件。
