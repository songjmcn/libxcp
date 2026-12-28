# XcpMasterWiring calmark 忙时重试 · 实施记录

- 日期：2026-12-28
- 范围：只调整 `XcpMasterWiring` 的 `calmark` / `calunmark` 握手，不修改产品逻辑或 CTest 总超时。

## 问题与修改

- 测试在 DAQ 刚启动后开始 B1 压力步骤；若命令 worker 尚忙，普通命令会被拒绝，而旧测试只等待登记成功标记，最终无法区分忙拒绝与执行结果未显示。
- 新增 `Tool.run_command_until_result()`：每 100 ms 最多重试一次，最多等待 5 秒；认可操作成功或达到目标状态的幂等结果；失败时保存尝试次数及最后结果行供 `check()` 打印。
- B1 的登记/取消登记步骤改用该握手，保留原有八轮检查和 fail-fast 语义。

## 验证

- `python3 -m py_compile tests/xcp_master_wiring_test.py`：通过。
- 使用隔离的假终端对象验证忙拒绝后重试成功、幂等结果判定、超时最后结果诊断及无忙拒绝时不重复提交：通过。
- `git diff --check`：通过；测试脚本保留 LF 行尾。
- 未运行完整 `XcpMasterWiring` CTest：当前克隆未初始化子模块，也没有构建出的 `xcp_master` / `xcp_slave_demo` 可执行文件。
