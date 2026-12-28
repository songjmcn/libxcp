# 蓝军整改：B12 根因诊断 + B10 CHANGELOG（诊断节点）

日期：2026-12-27　节点：B12 根因诊断 + B10 CHANGELOG（只诊断，不改产品代码/测试/门禁/workflow）
基线：`6906cc6`（分支 `feat_a2l_update`，PR #29 head）　依据：`docs/review/BLUE-TEAM-REVIEW-2.0.0.md` B12/B10

## 1. 结论摘要

| 项 | 结论 |
|---|---|
| B12-Linux `A2lExportSurface` | **既非基线产物真泄漏，也非基线门禁 Linux 分支缺陷**：容器同口径（增量 + 全新构建）均绿，门禁逻辑三向变异验证健全；CI 红**无法本地复现**，需 CI 日志（鉴权）或重跑裁定 |
| B12-macOS `XcpMasterWiring` | **【未完全交付】fail-fast 现场本地不可得**（pty 沙箱拒绝、本会话权限升级被禁用）。耗时证据推断为**快速断言失败（约 18–25s），不是 240s 超时**；非 pty 阶段本地全绿；给出假设排序与裁定路径 |
| 附带发现 | fix-gates **在途**（未提交）version script 白名单缺前导下划线 → Linux 0 导出 → 门禁必报「导出表为空」。**非基线问题**，已即时通报 lead |
| B10 | 新建根 `CHANGELOG.md`（CRLF，127 行），2.0.0 破坏性变更 + 迁移指引，全部条目经代码/git 实证核实 |

## 2. B12-Linux：证据链

### 2.1 CI 事实（公开 API，无需日志鉴权）

- PR #29（songjmcn/libxcp）：head=`6906cc6`，base=`1f17689`(master)；合并提交
  `b06a46fb` 的树 `ee94fb1430cde57d059503f93e699862ccb19c5c` **与 head 树逐字节一致**
  （`.review-tmp/b12/pr29.json`、`merge_commit.json`）→ CI 所跑源码 == 基线。
- build-linux job 61741915531：Configure/Build 均 success，**Test 步 failure（428s）**；
  annotation `1486:A2lExportSurface`（`.review-tmp/b12/linux_job.json`）。
- Test 步 428s ≈ 历史全量 509.22s − 8 个性能排除项 → **套件跑到了末尾**，门禁是在其
  轮次确定性失败，不是早期崩溃/超时（门禁本身 0.1s 级）。
- CI 日志端点 403（需仓库鉴权）——**失败的具体 FATAL_ERROR 分支未取得**，如实上报。

### 2.2 容器复跑（libxcp-linux-verify，ubuntu:22.04 / GCC 11.4 / CMake 3.22.1 / binutils 2.38）

- `/build` 增量：`ctest -R A2lExportSurface --output-on-failure` **Passed 0.09s**
  （`.review-tmp/b12/linux_ctest_export_surface.log`）；全量 1523/1523（509.22s），
  其中 `XcpMasterWiring` **Passed 6.65s**（`.review-tmp/b12/linux_wiring.log`）。
- `nm -D --defined-only libxcp_a2l.so` = **44 符号**，全部命中白名单。

### 2.3 CI 同口径排除（源码/旗标/依赖/工具链）

- Configure 旗标与 CI 完全一致（Release/Ninja/PIC ON/TESTS/TOOLS/EXAMPLES/ENABLE_LOG ON，
  `CMAKE_NM=/usr/bin/nm`，无 sanitizer）。
- 依赖内容同一性：fmt 11.2.0 tar.gz SHA256 与 `CMakeLists.txt:145` 锁定一致；
  glog v0.7.1、ftxui `f921fad`(v7.0.3)、googletest v1.15.2 均与 FetchContent 锁定一致
  （注入源 == CI 将下载的内容）。Boost 1.86.0 源码 b2 构建（CI 用 MarkusJx 预编译，
  唯一残留差异；但 Boost 为动态链接，其符号不进本库导出表，理论上不影响门禁）。

### 2.4 纯净基线全新构建（决定性实验）

- 容器内复制工作树 → `/tmp/baseline-src`，9 个被 fix-gates 在途修改的文件用
  `git show 6906cc6:<path>` 还原；host/容器 SHA256 逐条一致
  （`.review-tmp/b12/baseline-hashes-{host,container}.txt`）。
- 全新配置 + 构建 `libxcp_a2l` → **GATE_EXIT=0**：「44 个导出符号全部属于公开 API，
  无 Boost/上游/DTO 泄漏，无核心库符号」；version script 与符号清单均与 `/build`
  **逐字节一致**（job bash-e083ad95dd2449c4）。

### 2.5 门禁 Linux 分支三向变异验证（基线脚本，容器内）

| 变异库 | 内容 | 门禁结果 |
|---|---|---|
| fake_clean.so | 仅白名单符号 | **EXIT=0** 通过 |
| fake_unknown.so | 白名单 + 未标注 `ExtraNotAnnotated` | **EXIT=1**「未标注却外露」 |
| fake_forbidden.so | 白名单 + `boost::A2lBridgeLeak` | **EXIT=1**「禁止泄漏的符号」 |

另：0 导出库 → EXIT=1「导出表为空」（在途污染构建上实证）。
→ 基线门禁 Linux 分支（nm -D 解析、白/黑名单、空表判定）**双向逻辑健全**。

### 2.6 判定与建议（供 Lead 裁定 → fix-ci）

**判定**：基线产物无泄漏、基线门禁无 Linux 分支缺陷；CI 红属「同口径不可复现」，
剩余嫌疑仅为 runner 环境差异或偶发因素，**必须拿 CI 日志或重跑才能定案**。

建议（按优先级）：
1. **取 CI 日志**（需仓库鉴权，由用户/Lead 操作）：看 `A2lExportSurface` 的
   FATAL_ERROR 属哪一分支——「导出表为空」→ 查 CI 链接是否真用了 map；
   「未标注却外露」→ 查 visibility/version script 是否生效；「禁止泄漏」→ 查屏蔽链。
2. **重跑 CI**（workflow_dispatch 或空提交）验证是否偶发。
3. 门禁失败时增诊断输出（nm 原始输出前 20 行 + map 内容 + 链接命令回显）——
   **门禁文件归 fix-gates 所有，此建议转交**，本节点未改。
4. Test 步失败时上传 `build/Testing/Temporary/LastTest.log` 为 artifact
   （workflow 改动，需 Lead 批准）。

## 3. B12-macOS：受限取证与推断

### 3.1 限制（如实上报）

- 本地 `XcpMasterWiring` 因 pty 分配被沙箱拒绝而 Skipped（退出码 77）；
  本会话为子代理，**权限升级被禁用**（approval prompts disabled），无法无沙箱直跑。
- CI 日志 403。**fail-fast 现场（首个 FAIL 阶段 + 最近等待 + TRANSCRIPT TAIL）未取得**。

### 3.2 本地可做的无 pty 验证（基线二进制，全部通过）

- `xcp_slave_demo --generate-a2l --transport tcp --bind 127.0.0.1 --port 5599
  --output-dir .review-tmp/b12/macos-gen` → GEN_EXIT=0，「A2L 已生成并通过桥接解析」
  （xcp_slave_demo.a2l 17008B + XCP_104.aml）→ **新装载器/映射层在 macOS 本地工作正常**。
- 从站 TCP 启动 → 端口就绪（SLAVE_PORT_READY）。
- 本地 macOS 全量（蓝军当场）1523/1523，A2L 子集 99/99 → 除交互 TUI 路径外均绿。

### 3.3 耗时推断：快速失败，而非 240s 超时

| 场次 | Test 步总时长 | wiring 耗时 | 其余测试 |
|---|---|---|---|
| 2026-12-25 CI（修复前，code-plan/CI双失败_可观测性与TSan修复_实施记录.md:16） | ≈787s | **240.28s 超时** | ≈547s |
| 2026-12-27 CI（本次，macos_job.json steps 实证） | **565s** | ≈18–25s（565−≈540–547） | ≈540–547s |

其余测试耗时与历史一致（≈547s）→ 本次 wiring **没有**撞 240s 超时，而是
fail-fast 机制生效后的**快速断言失败**（单个 20s 等待耗尽 + 清理，或
unexpected_exception 立即中止）。脚本已把现场打印进 CI 日志
（`tests/xcp_master_wiring_test.py:266`「[stage] FAIL」、`:272`「最近等待」、
`:423` unexpected_exception、`:428` TRANSCRIPT TAIL）——**取日志即可定案**。

### 3.4 跨平台对照

- Linux 容器 wiring **Passed 6.65s**；CI sanitize-thread（Linux x86 TSan）**success**
  → 产品逻辑在 Linux/x86 健全。
- 单动态库架构下 wiring 在 macOS **从未真绿过**（本地 Skipped、CI 红）；
  Windows 无此用例（无 pty）。macOS-26/arm64 是唯一未覆盖组合。

### 3.5 假设排序（待日志裁定）

1. **runner 时序/容量**：本次 run annotation 明示 arm64 runner 容量受限排队；
   拥塞下单个 20s 等待（`wait/wait_status/wait_result` 默认 timeout=20.0，
   `tests/xcp_master_wiring_test.py:183/187/191`）可能耗尽 → 环境敏感，非产品缺陷。
2. **macOS-26/arm64 特有产品问题**：交互路径（FTXUI pty 渲染、TCP 连接、DAQ 启动）
   在 AppleClang 21/libc++ 或 arm64 弱内存模型下的行为差异（x86 TSan 覆盖不到 arm64）。
3. **macos-26 镜像终端环境差异**（TERM/pty 行为）导致帧检测失败。

### 3.6 裁定路径与具体建议（供 Lead → fix-ci）

1. **取 CI 日志**（需鉴权）：首个 `FAIL [stage]` + 「最近等待」+ TRANSCRIPT TAIL
   直接定位阶段；或**重跑 CI** 看是否偶发。
2. **用户本地无沙箱直跑**（一条命令即可取现场）：
   `python3 tests/xcp_master_wiring_test.py --tool cmake-build-release/tools/xcp_master/xcp_master --slave cmake-build-release/examples/xcp_slave_demo/xcp_slave_demo`
3. 若日志证实是等待耗尽（假设 1）：把每段等待预算做成可配置
   （如环境变量 `XCP_WIRING_WAIT_S`，默认 20，CI 传 40），改
   `tests/xcp_master_wiring_test.py:183/187/191` 的默认值来源——最小改动；
   **先拿日志再动手，不得盲改**。
4. 若日志指向产品阶段失败：按阶段对症修（连接→transport；DAQ→布局/事件路径），
   并考虑在 arm64 上重复跑（`ctest --repeat until-fail:3 -R XcpMasterWiring`）抓时序。
5. macos.yml Test 步失败时上传 LastTest.log artifact（workflow 改动需 Lead 批准）。
6. 发布口径：本地验证必须如实标注 Skipped（蓝军修复方向③），不得把跳过表述为通过。

## 4. 附带发现：fix-gates 在途 version script 缺陷（已通报 lead）

- 现象：用**当时工作树**（含 fix-gates 未提交改动）在容器全新构建 →
  `nm -D --defined-only` = **0 符号**；基线门禁报「导出表为空」GATE_EXIT=1。
- 根因：`thirdparty/a2l-sdk/CMakeLists.txt:193` 起白名单改为精确 mangled 前缀但
  **缺前导下划线**（如 `ZN7calmcar3xcp3a2l9A2lBridge*;`），Linux 实际符号为
  `_ZN7calmcar…`，整名 glob 匹配不到 → `local: *;` 压掉全部导出。
- 基线 map 为 11 个宽 glob（`*A2lBridge*` 等），无此问题（44 符号正常）。
- **与 CI 失败无关**（CI 跑的是已提交基线），但若合入将必然导致 Linux CI 门禁红。
  建议 fix-gates 给每个 pattern 补 `_` 前缀并在容器重验 44 符号。本节点未改其文件。

## 5. B10：CHANGELOG.md（已交付）

- 新建根 `CHANGELOG.md`：**CRLF**（参考同目录 README.md 习惯），127 行，单一行尾
  （裸 LF=0 已验证）；新文件未跟踪，`git diff --numstat` 无整文件漂移问题。
- 内容：2.0.0（未发布）相对 1.3.0 的破坏性变更 6 条 + 迁移指引 + 保持不变清单。
- **逐条核实**（不照抄陈旧表述）：

| 条目 | 实证来源 |
|---|---|
| XcpMasterOptions 替换三参构造 | include/libxcp/xcp_master.hpp:225-257/:272-273；旧签名 dfc5da2^:119-121 |
| 删 DTO C ABI（7 文件 + kLibA2lAbiVersion=12） | git show 6906cc6 --stat（liba2l_api.hpp 1015 行等）；旧 liba2l_api.hpp:98 |
| 目标改名 libxcp::a2l（旧 liba2l::liba2l/a2lbridge/measurement_adapter 退役） | 旧/新 thirdparty/a2l-sdk/CMakeLists.txt、tests/CMakeLists.txt 对比 |
| ErrorCode::AbiMismatch 删除、Internal 17→16 | a2l_result.hpp:35-54 新旧对比 |
| ③④ 迁核心（命名空间 calmcar::xcp→calmcar::xcp::measurement） | 新旧 measurement_runtime_profile.hpp 对比 |
| 产物名 xcp_a2l.dll / libxcp_a2l.so / libxcp_a2l.dylib | OUTPUT_NAME xcp_a2l（CMakeLists:136）；win_verify.failed3.log:688、容器/本地目录实证 |
| 动态 Boost 仍是运行期依赖（纠正「整体吞入」口径） | 容器 ldd libxcp_a2l.so 见 libboost_locale |
| 版本锚定「上一版本 1.3.0」 | dfc5da2^ VERSION 1.3.0；tag v1.3 树内已 2.0.0（错位），故不声称 tag 对应 |

## 6. 权限/环境限制清单（如实上报）

1. macOS 无沙箱直跑 wiring：本会话权限升级被禁用 → **fail-fast 现场未取得**（3.1）。
2. CI 详细日志：logs 端点 403 需仓库鉴权 → Linux 失败分支、macOS 失败阶段未取得。
3. docker 容器操作：本会话已获准执行（复跑/全新构建/变异验证均完成）。
4. 容器对 GitHub release 资产直连不稳（fmt 下载 TLS EOF）→ 改用注入源同一性验证绕过，
   不影响结论（2.3）。

## 7. 产物清单

- `CHANGELOG.md`（新建，CRLF）
- `code-plan/蓝军整改_B12诊断_B10CHANGELOG.md`（本文件，LF）
- `.review-tmp/b12/`：pr29.json、merge_commit.json、linux_job.json、macos_job.json、
  linux_ctest_export_surface.log、linux_wiring.log、baseline_a2l_export_surface_check.cmake、
  baseline_a2l_sdk_CMakeLists.txt、baseline-hashes-{host,container}.txt、macos-gen/
- 容器内：/tmp/baseline-src（纯净基线）、/tmp/baseline-build（全新构建，门禁绿）、
  /tmp/gate-neg/（三变异库 + 门禁输出）、/tmp/ci-repro（在途污染版，0 导出证据）
- 未改任何产品代码/测试/门禁脚本/workflow；git 仅只读命令。
