# XCP V1.5 协议层测量与标定需求评估

2026-12-21 · libxcp Master · 当前工作区静态分析

## 1. 结论与适用条件

**常规在线测量和标定有可用路径；不能据此判定通用 ECU 接入或量产标定闭环已满足。** 最重要的差距不是缺少基本命令，而是多 ODT 的报文解释，以及高层接口能否把底层能力组合成可验证的操作。

| 使用场景 | 判断 | 接入条件或限制 |
|---|---|---|
| 低频轮询、读参数原值 | 满足基本需求 | 地址、扩展、粒度、字节序正确，设备允许上传；逐次读取不保证同一事件快照 |
| 周期同步测量 | 有条件满足 | 建议先限定动态 DAQ、MIN_DAQ=0、每列表一个 ODT，确认识别字段、事件、带宽与时间单位；Absolute 另限列表 0 |
| 同列表多 ODT，带 DTO CTR 或时间戳 | 暂不通过通用验收 | 后续 ODT 可能被错切，见 M1、M2；不是所有多 ODT 配置都受影响 |
| 在线 RAM 参数调整 | 满足基本需求 | 资源已开放、页可写，写后由调用方显式读回；若要求 ECU 立即使用，还要确认 ECU 活动页 |
| 换页、复制、位修改、标定保存 | 有条件满足 | 依赖从站可选命令；保存和校验有底层实现，不等于门面自动完成 |
| 断电保持、上电续采、多 ECU 统一时间轴 | 证据不足 | 需要独立的持久化、重启恢复和同步精度验收，不能由单次命令成功推断 |

判据：从 Master 实际调用路径评估，不把 Slave 的强制命令表当成 Master 认证清单。依据[协议层 V1.5](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L2803-L2893) §7.4 表 24–29，非标准命令组的强制性随资源和配置类型而定；可选命令未实现可返回 `ERR_CMD_UNKNOWN`。未提供目标 ECU 能力表、采样频率、允许丢帧率或保存时限，本报告不承诺这些指标。范围不含 STIM、刷写、传输层认证或完整 A2L 编辑器。未编译、运行测试或连接 ECU；测试引用仅表示已有用例，不代表本次通过。

## 2. 规范与实现对照

| 规范要求 | 实现证据 | 评价 |
|---|---|---|
| 表 24：会话、状态、可选资源解锁 | [连接与能力查询](../src/xcp_master.cpp#L450-L510)、[Unlock](../src/xcp_master.cpp#L1461)、[状态解析](../src/response_parser.cpp#L282) | 有会话和资源解锁路径；受保护 ECU 仍需项目提供合法的密钥计算接口，连接成功不表示可写 |
| [轮询](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L988)、表 24 上传 | [MemoryAccess](../src/memory_access.cpp#L80-L160) | 短读及 SET_MTA + UPLOAD 分段读取；适合诊断和慢变量，不替代事件同步 DAQ |
| 表 27–29：静态清表、动态分配、写入、启动和停止 | [写 Entry 与静态配置](../src/xcp_master.cpp#L724-L885)、[停止](../src/xcp_master.cpp#L935-L967)、[动态配置和同步启动](../src/xcp_master.cpp#L1216-L1321) | SET_DAQ_PTR / WRITE_DAQ、SET_DAQ_LIST_MODE、START_STOP_DAQ_LIST / SYNCH 以及 FREE_DAQ → ALLOC_DAQ → ALLOC_ODT → ALLOC_ODT_ENTRY 均有路径。高层 Prepare 固定走动态配置，不能直接替代静态路径 |
| 表 27：可选控制面、Packed | [列表回读](../src/xcp_master.cpp#L1422-L1450)、[Packed 协商](../src/xcp_master.cpp#L1934-L2045)、[测量会话](../src/measurement/measurement_session.cpp#L270-L350) | 支持批量写、计数器、打包协商；计数器启用依赖回读，Packed 还要求周期事件和实际 prescaler。证据不足时 Prepare 可失败，并非总会自动退回普通测量 |
| 时钟观测与时间关联 | [时钟接口](../include/libxcp/xcp_master.hpp#L647-L701)、[时间转换](../src/measurement/measurement_session.cpp#L541-L549) | 可查询响应格式、读取时钟和原始时钟信息。未知单位不能当作纳秒；一次 GET_DAQ_CLOCK 不能证明跨 ECU 同步 |
| 表 25：DOWNLOAD 必选，其他写方式可选 | [分段下载](../src/memory_access.cpp#L254-L285)、[块写与短写](../src/memory_access.cpp#L316-L460)、[DOWNLOAD_MAX](../src/command_executor.cpp#L1909-L1914)、[MODIFY_BITS](../src/xcp_master.cpp#L1666) | 有基础写、短写和位修改；块模式默认关闭，DOWNLOAD_MAX 有执行器入口，不代表普通写自动选择该命令 |
| 表 26：页与段管理 | [页与段接口](../src/xcp_master.cpp#L1603-L1673) | 可查询处理器、段、页，切换及查询活动页、设置及查询冻结状态、复制页；不等同于从站支持全部操作 |
| [BUILD_CHECKSUM](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L3671)、[STORE_CAL_REQ](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L3402) | [显式校验及保存](../src/memory_access.cpp#L467-L559) | 可独立进行校验与保存请求，须区分写响应、数据一致、保存完成和断电验证四个结论 |

## 3. 影响测量正确性的发现

### M1 · 高：DTO CTR 在非首 ODT 被当作有效计数器

[图 55、56](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L2494-L2512)明确：每个列表的一个采样周期中，仅首 ODT 携带 CTR；WORD aligned 时只在首帧替换 FILL。这里指 DAQ 计数器，不是以太网帧头 CTR。

[规划器](../src/measurement/measurement_planner.cpp#L298-L325)允许同一列表产生多个 ODT。[工作线程](../src/measurement/measurement_session.cpp#L519-L533)给整组帧设置同一个 `counter_enabled`，[解码器](../src/daq/dto_envelope_decoder.cpp#L134-L160)没有用首 ODT 条件限制取值。

**最小判别例（静态推演）**：相对 BYTE 标识、列表 0、无时间戳、每 ODT 两字节数据。首帧 `00 00 07 11 22`，次帧 `01 00 33 44`。规范预期次帧无 CTR、净荷 `33 44`；现有分支会取 `33` 为 CTR，只余 `44`。可能导致长度错误、丢帧或数据错位。WORD aligned 不额外吃净荷，但可能把 FILL 计入[缺口统计](../src/measurement/measurement_session.cpp#L604-L625)。因此不能用该统计直接证明链路丢包。

### M2 · 高：多 ODT 时间戳依赖非默认配置，Absolute 还有额外限制

[图 58](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L2534-L2550)规定时间戳在 DAQ 周期首 ODT。会话的[首帧开关默认关闭](../include/libxcp/measurement/measurement_session.hpp#L230-L236)，[解码条件](../src/daq/dto_envelope_decoder.cpp#L162-L182)又明确排除 Absolute。因此在已启用时间戳且位宽非零时，相对标识要显式设置 `SetTimestampFirstOdtOnly(true)`；Absolute 即使设置也不能据此跳过后续帧时间戳。后续帧的首批数据可能被解释为时钟。单 ODT 不触发此差异。验收应同时检查原始值、有效标记和净荷，不能只看有无回调。

### M3 · 中：非零 MIN_DAQ 的高层自动规划与底层校验不一致

[规范 4930–4936 行](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L4930-L4936)规定可配置编号从 MIN_DAQ 开始。底层[按 MIN_DAQ 校验](../src/xcp_master.cpp#L1144-L1169)，但[规划器从 0 编号](../src/measurement/measurement_planner.cpp#L255-L299)，[Prepare 原样传递](../src/measurement/measurement_session.cpp#L250-L268)。例如已取证 MIN_DAQ=2，首个可配置列表应为 2，高层生成 0，将被拒绝。底层手工指定合法编号与高层按名称自动规划必须分别验收。[已有编号测试](../tests/xcp_daq_test.cpp#L1162-L1196)覆盖前者，不能证明后者。

### 其他边界

- Absolute 在高层只允许一个列表且编号为 0；数组需满足运行时能力，单变量不能跨 ODT，见[容量与数组约束](../src/measurement/measurement_planner.cpp#L85-L108)及[容量检查](../src/measurement/measurement_planner.cpp#L199-L214)。大数组或多事件计划不能只看总带宽。
- [DAQ 保存与 RESUME](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L656-L729)要求选择列表、保存配置 ID、恢复通信参数并核对配置。已有[请求位定义](../include/libxcp/protocol_types.hpp#L929-L930)，未见高层完整续采流程。普通重新配置不等于上电自动续采。

## 4. 标定闭环的实际边界

**C1 · 高（若以写返回作为验收）**：[WriteMemoryBytes](../src/xcp_master.cpp#L713-L718)仅委托 `WriteBytes`，写路径不自动调用 `VerifyBytes`。不能将无异常解释为已读回，更不能解释为已保存。底层[校验接口](../src/memory_access.cpp#L467-L512)优先使用从站返回的校验算法，本地不可复现或校验命令不可用时可回读。校验不一致是 `Mismatch`，后备读取失败是 `Indeterminate`，均不得判成功；命令异常还须单独处理。多段写失败不能假定前段已回滚。

**C2 · 中（若要求断电保持）**：`RequestCalibrationStore` 发送 SET_REQUEST 后轮询 GET_STATUS，区分 Completed、Pending、Unknown；不支持请求则报错。校验、保存及块写开关属于 [MemoryAccess](../include/libxcp/memory_access.hpp#L210-L255)，[XcpMaster 内部持有该对象](../include/libxcp/xcp_master.hpp#L1063)，未见对应公共转发。仅使用门面的业务可显式读回比对，但不能假定能在同一门面会话直接调用底层保存。此为接口覆盖差异，不是缺失 DOWNLOAD。

**C3 · 页语义**：[ECU 访问、XCP 读与写权限彼此独立](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L1404-L1410)。XCP 页回读一致并不证明 ECU 正在使用该页；[FREEZE](../docs/Asam-Ae-Mcd-1-Xcp-Bs-Protocol-Layer-v1-5-0.md#L4346)只选择保存涉及的段。业务验收要记录原页、目标页、实际活动页和保存结果。曲线、地图、轴点及复杂记录布局的一致更新还需独立验证上层地址映射、换算与恢复，不由字节下载证明。

## 5. 建议验收顺序（未执行）

| 优先级 | 验收场景 | 通过条件 |
|---|---|---|
| 1 | 同列表两 ODT，分别测试 CTR、时间戳、两者同时开启；遍历 Absolute、RelativeByte、RelativeWord、RelativeWordAligned | 只在首帧读取相应字段；次帧原值逐字节一致，FILL 不产生计数；连续周期无伪缺口 |
| 1 | 在线写入、拒写、响应丢失、回读不符、读回失败 | 明确区分已写、未确认和不一致；位修改及复制页不盲目重放，记录 ECU/XCP 两侧页号 |
| 2 | MIN_DAQ=0/2，静态与动态从站，按名称规划与手工配置对照 | 不覆盖预定义列表；合法编号可启动并正确路由，受限组合明确拒绝 |
| 2 | 保存请求正常、超时、状态读取失败、设备不支持，随后在授权台架重启核验 | 仅可确认状态判完成；重启后目标页与预期值一致才判断电保持 |
| 3 | 目标频率下同时运行 DAQ 与标定，含 Packed、计数回卷、负载峰值 | 依据项目定义的采样周期、时钟误差、队列丢弃率和写入时延验收；当前无指标，不下性能结论 |

已有用例可作为回归起点：[Packed 实际降频因子](../tests/daq_packed_mode_test.cpp#L908-L954)、[块写、校验与保存](../tests/calibration_block_test.cpp#L587-L840)、[位修改及页操作响应丢失](../tests/xcp_master_integration_test.cpp#L1014-L1241)、[TCP 标定写后读回](../tests/xcplite_tcp_interop_test.cpp#L330)。这些证据不能替代目标 ECU 上的组合验证。

**决策建议**：限定设备和配置的在线测量、临时标定可进入台架验证。若项目要求通用多 ODT 解码，先以 M1、M2 为准入条件；若要求参数永久生效，先明确业务可调用的保存路径并取得断电复核证据。两类验收应分别签结论。
