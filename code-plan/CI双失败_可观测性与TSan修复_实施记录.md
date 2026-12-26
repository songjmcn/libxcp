# CI 双失败：接线测试可观测性与 TSan 兼容修复 · 实施记录

- 日期：2026-12-25
- 分支：`feat_update_xcp_master`
- 授权：用户同意按前述方案开始修改（2026-12-25）。
- 范围：只处理 CI 暴露的 macOS 接线测试超时可观测性问题，以及 Linux
  `sanitize-thread` 中 `xcp_master` 未接入既有 GCC 11 TSan 兼容 shim 的问题。
- 约束：不关闭或放宽 TSan 检查，不设置 `continue-on-error`，不改超时上限。
  本轮仅修改本机文件，未提交、未推送，因此尚无远端 CI 复跑结果。

## 1. CI 现象与判断依据

### 1.1 macOS `build-macos`：`XcpMasterWiring` 超时

- 用户提供的 CI 日志显示测试 `1513/1523 XcpMasterWiring` 超时
  `240.28 sec`，该 job 其余测试通过，整体用时约 787 秒。
- 接线测试的 `add_test` 使用 `python` 无缓冲选项；Python 输出接管道时默认
  全缓冲。CTest 超时直接杀进程，脚本的 `finally` 来不及打印现场，导致日志
  中只有超时结论，看不到第一个失败检查。
- 脚本原 `wait()`/`wait_status()`/`wait_result()` 默认各等 20 秒，检查函数
  发现失败只追加列表、继续后续依赖检查；一个早期 UI 标记未命中会被后续多个
  20 秒等待放大，最终先撞上 240 秒 CTest 超时。
- 因此本轮解决的是「超时日志不可诊断」这一确定性问题；具体是哪一个标记
  首先未命中，仍需复跑后看新日志才能确定，不能从现有日志推断。

### 1.2 Linux `sanitize-thread`：接线回归失败

- 该 job 的失败步骤约 7 秒结束，annotation 中「ThreadSanitizer 检测到
  数据竞争」是 `.github/workflows/linux.yml` 在 `if: failure()` 时输出的
  固定文案，任何失败都会打印，不能当作确实存在数据竞争的证据。
- B3 方案 A 把 `xcp_master` 及示例纳入 TSan 构建并运行接线测试；
  `xcp_master` 自身与静态链接的 `libxcp` 使用
  `std::condition_variable::wait_until`（如 `tools/xcp_master/main.cpp:4560`
  等位置）。此前 GCC 11 的 libtsan 不拦截 `pthread_cond_clockwait`，
  既有 `tests/tsan_cond_clockwait_shim.cpp` 只通过
  `tests/CMakeLists.txt` 加到 `libxcp_tests`，没有覆盖 `xcp_master`。
- 据此判断最可能的新增失败点是 GCC 11 libtsan 对上述等待路径的已知误报，
  而不是 B1 修复重新引入竞争。本轮按该路径补齐 shim；由于缺少该 job 的
  详细测试输出，仍需 Linux CI 复跑确认，不能宣称已经定位到唯一根因。

## 2. 修改清单

| 文件 | 增 / 删 | 修改 |
| --- | --- | --- |
| `tests/xcp_master_wiring_test.py` | +83 / -30 | 分阶段 fail-fast、立即刷新输出、等待超时上下文、周期性线程栈转储、清理后关闭转储 |
| `examples/xcp_slave_demo/CMakeLists.txt` | +3 / -1 | `add_test` 的 Python 命令加 `-u`，补充原因注释 |
| `tests/CMakeLists.txt` | +8 / -1 | 既有 GCC 11 + TSan 条件内给 `xcp_master` 目标复用 shim |
| `tests/tsan_cond_clockwait_shim.cpp` | +2 / -2 | 注释说明覆盖目标更新；仅补文末换行，行为不变 |
| `code-plan/TSan报错排查_GCClibtsan误报结论.md` | +4 / -0 | 追加 2026-12-25 更新，避免旧文「只加进 libxcp_tests」误导 |

### 2.1 接线测试：输出与 fail-fast

- 新增 `WiringAbort`（`tests/xcp_master_wiring_test.py:48`）作为内部中止信号，
  不代表新的业务状态；失败项仍由 `check()` 打印并记录到 `failures`。
- 新增 `Tool._wait_until()`（`:163`）供 `wait()`、`wait_status()`、
  `wait_result()` 共用；超时时保存「等待当前帧/状态栏/最新命令结果超时
  （20.0s）：未出现 '…'」，`check()` 失败时立即打印「最近等待」。
- `main()` 定义阶段名（启动、TUI 就绪、连接端点 A、首次启动采样、B1 标定
  视图刷新、切换到端点 B、跨端点连接 B、切回端点 A、同端点自动恢复、最终
  检查）。`check(name, ok, fatal=True)`（`:258`）在所有依赖型检查失败时抛
  `WiringAbort`；只有相互独立的 `no_command_rejected` 与 `no_tsan_warning`
  设为 `fatal=False`，避免遮蔽前一个真实失败。
- 每个 PASS/FAIL 标记和失败详情都 `flush=True`；`finally` 中的
  `TRANSCRIPT TAIL` 在清理前打印并刷新，ABORT/FAILURES 也刷新。`add_test`
  的 `-u` 与脚本内 flush 双重保证 CTest 超时被杀前能看到首个失败。
- 新增 `faulthandler.dump_traceback_later(30, repeat=True)`（`:248`），并在
  `finally` 收尾时 `cancel_dump_traceback_later()`（`:440`）。该转储用于区分
  「多个等待累计」和「底层调用阻塞」；正常约 6 秒的用例不会触发它。
- 非 `WiringAbort` 异常也会记录 `unexpected_exception`、打印阶段与 traceback，
  经 `finally` 保留界面现场。原有检查顺序与语义不变，只是失败后立即停止依赖
  检查，并在 cleanup 之前输出诊断。

### 2.2 `xcp_master` 接入 TSan 兼容 shim

- `tests/CMakeLists.txt:127` 在原有条件内增加：

  ```cmake
  if(TARGET xcp_master)
    target_sources(xcp_master PRIVATE tsan_cond_clockwait_shim.cpp)
  endif()
  ```

- 条件仍是 `LIBXCP_SANITIZER=thread`、`CMAKE_CXX_COMPILER_ID=GNU`、
  `CMAKE_CXX_COMPILER_VERSION < 12`；`if(TARGET xcp_master)` 确保未构建工具时
  不会因目标缺失而报错。普通构建、Clang、GCC 12+ 不注入，`libxcp` 库本体
  仍不包含 shim，只影响 `xcp_master` 及测试可执行文件。
- 不是对失败做放行：TSan 仍以非零退出与脚本 `no_tsan_warning` 断言作为硬门。

## 3. 验证结果（本机，Release / 允许 pty）

### 3.1 语法与 CTest 注册

- `python3 -m py_compile tests/xcp_master_wiring_test.py` → 通过。
- `cmake -B cmake-build-release -S .` → 重新配置成功。
- `ctest -N -R '^XcpMasterWiring$' -V` 显示命令为
  `<python> "-u" tests/xcp_master_wiring_test.py --tool ... --slave ...`。

### 3.2 接线测试

- `ctest -V -R '^XcpMasterWiring$' --output-on-failure --timeout 240`
  → **Passed 6.43 sec，ALL PASS**。
- 用 /tmp 下临时假工具注入 `connect_A` 失败（不提交）：输出
  `[连接端点 A] FAIL connect_A`、`最近等待: 等待状态栏超时（20.0s）：…`
  与 `ABORT`，不再执行后续检查；约 23 秒后以 1 退出（20 秒等待 + 3 秒
  `close` 等待）。这验证了 fail-fast 把 240 秒超时变为快速失败并保留现场。

### 3.3 全量 Release 测试

- 命令：`ctest --output-on-failure --timeout 180 -E
  "XcpMasterRenderBenchTest|a2l_ui_perf_gen|a2l_perf_gen|ParseLargeFileUnderBudget"`
  （沿用项目非性能全量口径）。
- 结果：**exit 0，100% tests passed，0 tests failed out of 1522**；
  用例总数 1523，1 个 Disabled、2 个 Skipped；`XcpMasterWiring` 通过
  （6.78 秒），总用时 **421.81 秒**。

### 3.4 本机 TSan 接线回归

- 复用 `/tmp/libxcp-tsan` 的 TSan 构建（RelWithDebInfo、AppleClang、
  `-DLIBXCP_SANITIZER=thread`），以与 CI 一致的
  `TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 history_size=7"`
  直接运行接线脚本 → **exit 0，51 项 PASS，日志无 `ThreadSanitizer`**。
- 该构建的 `LIBXCP_BUILD_TESTS=OFF`，所以直接运行脚本而非 CTest 注册项；
  被测 `xcp_master`/`xcp_slave_demo` 与 CI 同为 TSan 构建。
- **限制**：本机是 AppleClang，GCC 11 的 shim 条件分支不会生效；这次
  TSan 通过只验证脚本改动可用、AppleClang TSan 下 B1 路径无告警，不能替代
  Linux GCC 11 CI 对该分支的实证。

## 4. 行尾与复核

- 改动均保留原行尾：`tests/xcp_master_wiring_test.py`、`tests/CMakeLists.txt`、
  `examples/xcp_slave_demo/CMakeLists.txt`、`tests/tsan_cond_clockwait_shim.cpp`
  与两份 code-plan 文档均为 LF；`git diff --numstat` 仅有上表少量增删，无整
  文件增删。`git diff --check` 无输出。
- 本轮未改 `.github/workflows`、未改产品业务 C++ 逻辑、未提交、未推送。

## 5. 遗留与下一步

1. 提交并推送后复跑 `build-macos` 与 `sanitize-thread`：macOS 应能在约 20 秒
   内给出首个失败标记（若有）；Linux 应验证 GCC 11 shim 是否消除误报。
2. 若 Linux 仍失败，必须从该 job 实际获取首个 TSan 栈或失败断言，再针对
   真实原因修复；不要靠删除断言、关闭 TSan 或提高超时掩盖。
3. 若 macOS 首次失败来自新的 UI 标记，按新日志中的阶段名与最近等待继续处理；
   此次只改善可观测性与失败速度，不改变 B1/B2/B3 的功能断言。
