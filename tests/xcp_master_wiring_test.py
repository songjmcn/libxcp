#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""B2/B3 端到端接线测试：复用 xcp_slave_demo 双实例驱动 xcp_master 终端工具。

验证两件事：
  * B2（自动恢复端点指纹）：断开后切到不同端点再 connect，必须取消自动恢复
    并要求重新 watch 确认；只有与断开前采样端点一致时重连才自动恢复采样。
  * B1（标定视图刷新线程安全）：在命令 worker 线程上反复 calmark/calunmark，
    与 UI 线程渲染并发；在 ThreadSanitizer 构建下不得出现数据竞争告警。

本测试需要伪终端（pty）。在禁止分配 pty 的环境（如部分沙箱）或 Windows 上
以退出码 77 跳过（CTest SKIP_RETURN_CODE=77），不做假通过。

需要允许分配 pty；被沙箱拦截时以 77 跳过。Linux 与 macOS CI 会真正执行。

等待预算：UI 等待默认 20s，可经环境变量 XCP_WIRING_TIMEOUT_S 放宽
（macOS CI 传 40；缺失/非法值回退 20），只改等待预算，不改断言。
"""
import argparse
import faulthandler
import json
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import fcntl
import threading
import time
import traceback

SKIP = 77
ANSI = re.compile(
    rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b\][^\x07]*\x07|\x1b[()][0-9A-B]|\x1b[=>]|\r")
# FTXUI 把 xterm F7 序列解析为 Event::F7；工具默认在导航态，必须先按 F7
# 才能进入命令输入模式。
F7 = "\x1b[18~"
# FTXUI 的 F2 事件序列；用来切到「命令结果」视图，命令反馈只在该视图渲染。
F2 = "\x1bOQ"
# 顶部六个视图标签中「命令结果」的零基下标。
RESULT_VIEW = 4
OBSERVE = "xcp_slave_demo::meas_fast.input"
CAL_SYMBOL = "xcp_slave_demo::cal.basic.real_32"


def wiring_timeout():
    """读取 UI 等待超时秒数（B12 防御性修复）。

    从环境变量 XCP_WIRING_TIMEOUT_S 读取 float：CI 共享 runner 负载高时
    默认 20s 等待可能耗尽（macOS CI 失败的疑似根因），workflow 传 40 放宽。
    缺失、非数字、非正数、NaN/Inf 一律视为非法值，回退默认 20.0；
    只改变等待预算，不改变任何断言逻辑。

    Returns:
        float: 等待超时秒数；非法输入恒返回 20.0。
    """
    try:
        value = float(os.environ.get("XCP_WIRING_TIMEOUT_S", ""))
    except ValueError:
        return 20.0
    if not (0.0 < value < float("inf")):
        return 20.0
    return value


class WiringAbort(Exception):
    """前置检查失败时终止后续依赖检查的内部信号。

    失败项已由 check() 记录并立即打印；该异常只用于跳过无法继续的步骤，
    避免一个早期未命中的 UI 标记被后续多个等待（默认 20s，可经
    XCP_WIRING_TIMEOUT_S 配置）放大成 CTest 超时。
    """


def reserve_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_port(port, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            c = socket.create_connection(("127.0.0.1", port), 0.3)
            c.close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


class Tool:
    def __init__(self, argv):
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.alive = True
        self.last_wait_failure = ""
        import pty
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            os.execv(argv[0], argv)
            os._exit(127)
        fcntl.ioctl(self.master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", 50, 200, 0, 0))
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        while self.alive:
            r, _, _ = select.select([self.master], [], [], 0.1)
            if not r:
                continue
            try:
                data = os.read(self.master, 65536)
            except OSError:
                break
            if not data:
                break
            with self.lock:
                self.buf.extend(data)

    def text(self):
        with self.lock:
            raw = bytes(self.buf)
        return ANSI.sub(b"", raw).decode("utf-8", "replace")

    def frame(self):
        """只返回最近一个完整 FTXUI 帧的文本。

        工具是累积读取 pty 输出的，旧的成功/失败提示会永久留在缓冲区里；
        只有当前完整帧才能代表界面现在的状态，避免等待断言被历史文本误满足。
        """
        with self.lock:
            raw = bytes(self.buf)
        # FTXUI 每帧先写 `\x1b[?25l` 并完整重绘；首帧不保证以 `?25h` 收尾
        # （实测同一个 pty 上初始多帧只有 ?25l），因此不能依赖 ?25h 定界。
        # 从最后一个 ?25l 之后截取，未写完的帧在下一轮等待中会被新帧替换。
        start = raw.rfind(b"\x1b[?25l")
        if start < 0:
            return ""
        return ANSI.sub(b"", raw[start:]).decode("utf-8", "replace").replace(
            "\x00", "")

    def status_line(self):
        """返回当前帧中的顶部状态栏（含连接与 DAQ 运行状态）。"""
        for line in self.frame().splitlines():
            if "XCP Master" in line:
                return line
        return ""

    def last_result_line(self):
        """返回「命令结果」视图底部最新一条结果文本，没有则返回 None。"""
        lines = self.frame().splitlines()
        for i, line in enumerate(lines):
            if "显示 " not in line or "PgUp/PgDn" not in line:
                continue
            for j in range(i - 1, -1, -1):
                content = lines[j].strip()
                if content.startswith("│"):
                    content = content[1:]
                if content.endswith("│"):
                    content = content[:-1]
                content = content.strip()
                if content:
                    return content
        return None

    def raw(self):
        with self.lock:
            return bytes(self.buf)

    def send(self, s):
        os.write(self.master, s.encode())

    def send_command(self, command):
        """先发送 F7 切到命令输入框，再输入命令并回车。"""
        self.send(F7 + command + "\r")

    def _wait_until(self, what, marker, probe, timeout):
        """轮询 probe() 直到包含 marker，并保存超时时的等待上下文。

        Args:
            what: 等待目标的名称，例如「状态栏」或「最新命令结果」。
            marker: 期望在等待目标中出现的标记。
            probe: 返回当前界面文本的可调用对象；可返回 None。
            timeout: 最长等待秒数。
        """
        end = time.time() + timeout
        while time.time() < end:
            value = probe()
            if value is not None and marker in value:
                self.last_wait_failure = ""
                return True
            time.sleep(0.1)
        self.last_wait_failure = "等待%s超时（%.1fs）：未出现 %r" % (
            what, timeout, marker)
        return False

    def wait(self, marker, timeout=None):
        """等待标记出现在当前帧（而不是历史输出）中。

        timeout 缺省时读 XCP_WIRING_TIMEOUT_S（见 wiring_timeout）。
        """
        if timeout is None:
            timeout = wiring_timeout()
        return self._wait_until("当前帧", marker, self.frame, timeout)

    def wait_status(self, marker, timeout=None):
        """等待顶部状态栏出现指定状态。

        timeout 缺省时读 XCP_WIRING_TIMEOUT_S（见 wiring_timeout）。
        """
        if timeout is None:
            timeout = wiring_timeout()
        return self._wait_until("状态栏", marker, self.status_line, timeout)

    def wait_result(self, marker, timeout=None):
        """等待最新一条命令结果文本出现指定标记。

        timeout 缺省时读 XCP_WIRING_TIMEOUT_S（见 wiring_timeout）。
        """
        if timeout is None:
            timeout = wiring_timeout()
        return self._wait_until("最新命令结果", marker,
                                self.last_result_line, timeout)

    def run_command_until_result(self, command, result_markers,
                                 timeout=5.0, retry_interval=0.1):
        """命令被 worker 忙拒绝时重试，直到出现收敛结果或超时。

        result_markers 可包含命令已完成的幂等结果（例如“已登记”或
        “已经登记”），这样在重试恰好跨过首次执行完成时仍能正确判定。
        """
        busy_marker = "操作正在执行；普通命令不排队，请稍后重试。"
        deadline = time.monotonic() + timeout
        attempts = 0
        last_result = self.last_result_line()

        while time.monotonic() < deadline:
            current = self.last_result_line()
            if current is not None:
                last_result = current
                if any(marker in current for marker in result_markers):
                    self.last_wait_failure = ""
                    return True

            if attempts == 0 or (current is not None and
                                 busy_marker in current):
                if attempts:
                    time.sleep(min(retry_interval,
                                   max(0.0, deadline - time.monotonic())))
                    current = self.last_result_line()
                    if current is not None:
                        last_result = current
                        if any(marker in current
                               for marker in result_markers):
                            self.last_wait_failure = ""
                            return True
                if time.monotonic() >= deadline:
                    break
                self.send_command(command)
                attempts += 1

            while time.monotonic() < deadline:
                current = self.last_result_line()
                if current is not None:
                    last_result = current
                    if any(marker in current for marker in result_markers):
                        self.last_wait_failure = ""
                        return True
                    if busy_marker in current:
                        break
                time.sleep(0.025)

        self.last_wait_failure = (
            "命令 %r 在 %.1fs 内未得到成功结果（尝试 %d 次）；"
            "最后结果行: %r" % (command, timeout, attempts, last_result))
        return False

    def close(self):
        try:
            self.send_command("quit")
        except OSError:
            pass
        # waitpid(pid, 0) 在工具未响应 quit 时会无限阻塞，使测试在清理阶段
        # 卡死而不打印失败原因。先带超时回收，再逐级升级信号。
        if not self._wait_exit(3.0):
            for sig, timeout in ((signal.SIGTERM, 2.0),
                                 (signal.SIGKILL, 2.0)):
                try:
                    os.kill(self.pid, sig)
                except OSError:
                    pass
                if self._wait_exit(timeout):
                    break
        self.alive = False
        self.reader.join(2.0)
        try:
            os.close(self.master)
        except OSError:
            pass

    def _wait_exit(self, timeout):
        """轮询回收子进程，超时返回 False，禁止无限等待。"""
        end = time.time() + timeout
        while time.time() < end:
            try:
                pid, _ = os.waitpid(self.pid, os.WNOHANG)
            except ChildProcessError:
                return True
            if pid == self.pid:
                return True
            time.sleep(0.05)
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tool", required=True)
    ap.add_argument("--slave", required=True)
    args = ap.parse_args()

    if os.name != "posix":
        print("SKIP: 非 POSIX 平台无 pty")
        return SKIP
    if not (os.path.isfile(args.tool) and os.path.isfile(args.slave)):
        print("SKIP: 工具或从站可执行文件缺失")
        return SKIP

    # CTest 超时会直接终止进程，来不及执行 finally 打印现场。周期性转储各
    # Python 线程的调用栈，用于区分多个 20 秒等待累计与底层调用阻塞。
    faulthandler.dump_traceback_later(30, repeat=True)

    pa, pb = reserve_port(), reserve_port()
    tmp = tempfile.mkdtemp(prefix="xcp_wiring_")
    a2l = os.path.join(tmp, "xcp_slave_demo.a2l")
    slaves = []
    tool = None
    failures = []
    stage = "启动"

    def check(name, ok, fatal=True):
        """打印检查结果；前置项失败时立即停止本次测试。

        Args:
            name: 检查项名称。
            ok: 检查是否通过。
            fatal: 失败时是否终止后续依赖检查；仅最终独立检查可设为 False。
        """
        print("[%s] %s %s" % (stage, "PASS" if ok else "FAIL", name),
              flush=True)
        if ok:
            return
        detail = getattr(tool, "last_wait_failure", "")
        if detail:
            print("  最近等待: " + detail, flush=True)
        failures.append(name)
        if fatal:
            raise WiringAbort(
                "阶段「%s」的前置检查 %s 失败，跳过后续依赖检查" %
                (stage, name))

    try:
        gen = subprocess.run(
            [args.slave, "--generate-a2l", "--transport", "tcp",
             "--bind", "127.0.0.1", "--port", str(pa), "--output-dir", tmp],
            capture_output=True, timeout=60)
        if gen.returncode != 0 or not os.path.isfile(a2l):
            print("SKIP: A2L 生成失败\n" + gen.stderr.decode("utf-8", "replace"))
            return SKIP

        proj = {
            "schema_version": 1, "a2l_path": a2l,
            "connection": {
                "transport": "tcp", "host": "127.0.0.1", "port": pa,
                "endpoint_from_a2l": False, "tcp_profile": "asam-v1.4",
                "packet_alignment_bits": 8, "protocol_version": None,
                "transport_version": None, "preset_xcplite": None,
                "a2l_snapshot_root": None},
            "session": {"mode": "daq", "interval_ms": None,
                        "module": None, "config_source": None},
            "observe": [OBSERVE], "calibrate": []}
        proj_path = os.path.join(tmp, "project.json")
        with open(proj_path, "w") as f:
            json.dump(proj, f)

        for port in (pa, pb):
            slaves.append(subprocess.Popen(
                [args.slave, "--transport", "tcp", "--bind", "127.0.0.1",
                 "--port", str(port)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        if not (wait_port(pa) and wait_port(pb)):
            print("SKIP: 从站端口未就绪")
            return SKIP

        try:
            tool = Tool([args.tool, "-c", proj_path])
        except OSError as e:
            print("SKIP: 无法分配 pty（%s）" % e)
            return SKIP

        stage = "TUI 就绪"
        # 先等首帧绘制完成，避免按键在终端进入原始模式前被消费。
        base_ready = tool.wait("XCP Master")
        check("tui_ready", base_ready)
        # 命令反馈只写入「命令结果/日志」面板，默认的「观测目录」视图看不到
        # 「DAQ 已启动」「待生效端点」等文本，必须先切到结果视图。
        tool.send(F2 * RESULT_VIEW)
        stage = "连接端点 A"
        tool.send_command("connect")
        check("connect_A", tool.wait_status("已连接 127.0.0.1:%d（TCP）" % pa))
        check("connect_A_idle", tool.wait_status("已停止"))
        stage = "首次启动采样"
        tool.send_command("watch")
        # 先等确认模态框真正出现再按键：提示文本先写入日志，模态框稍后
        # 才经 UI 线程打开；过早发送的按键会落进命令输入框而不生效。
        check("free_daq_prompt_1", tool.wait("危险操作确认 · 默认取消"))
        tool.send("y")
        check("daq_started_1", tool.wait_status("DAQ 运行中"))
        time.sleep(0.1)

        stage = "B1 标定视图刷新"
        # B1 压力：命令 worker 线程上反复登记/取消标定，触发跨线程视图刷新。
        for index in range(8):
            marked = tool.run_command_until_result(
                "calmark %s" % CAL_SYMBOL,
                ("已登记标定对象: ", "该变量已在标定名单: "))
            check("calmark_%d" % index, marked)
            time.sleep(0.05)
            unmarked = tool.run_command_until_result(
                "calunmark %s" % CAL_SYMBOL,
                ("已取消标定对象: ", "该变量不在标定名单: "))
            check("calunmark_%d" % index, unmarked)
            time.sleep(0.05)

        stage = "切换到端点 B"
        tool.send_command("disconnect")
        check("disconnect_1", tool.wait_status("未连接"))
        check("disconnect_1_idle", tool.wait_status("已停止"))
        tool.send_command("endpoint 127.0.0.1 %d" % pb)
        check("endpoint_set_B",
              tool.wait_result("端点已更新为 127.0.0.1:%d" % pb))
        check("endpoint_set_B_idle", tool.wait_status("已停止"))
        tool.send_command("endpoint")
        check("endpoint_query_B", tool.wait_result("修改用法: endpoint"))
        check("pending_endpoint_B", tool.wait("待生效端点: 127.0.0.1:%d" % pb))
        stage = "跨端点连接 B"
        tool.send_command("connect")
        check("connect_B", tool.wait_status(
            "已连接 127.0.0.1:%d（TCP）" % pb))
        check("cross_endpoint_cancel", tool.wait("自动恢复已取消"))
        check("cross_endpoint_idle", tool.wait_status("已停止"))
        # 跨端点不得自动恢复采样。
        check("cross_no_autoresume",
              "自动恢复采样：重发 FREE_DAQ" not in tool.frame())
        # 必须重新手动确认 FREE_DAQ。
        tool.send_command("watch")
        check("free_daq_prompt_2", tool.wait("危险操作确认 · 默认取消"))
        tool.send("y")
        check("daq_started_2", tool.wait_status("DAQ 运行中"))
        time.sleep(0.1)

        stage = "切回端点 A"
        tool.send_command("disconnect")
        check("disconnect_2", tool.wait_status("未连接"))
        check("disconnect_2_idle", tool.wait_status("已停止"))
        tool.send_command("endpoint 127.0.0.1 %d" % pa)
        check("endpoint_set_A",
              tool.wait_result("端点已更新为 127.0.0.1:%d" % pa))
        check("endpoint_set_A_idle", tool.wait_status("已停止"))
        tool.send_command("endpoint")
        check("endpoint_query_A", tool.wait_result("修改用法: endpoint"))
        check("pending_endpoint_A", tool.wait("待生效端点: 127.0.0.1:%d" % pa))
        tool.send_command("connect")
        check("connect_A_again", tool.wait_status(
            "已连接 127.0.0.1:%d（TCP）" % pa))
        # 采样端点上一次是 B；改走又改回 A 同样丢自动恢复（方案 A 的保守代价）。
        check("return_to_A_cancel", tool.wait("自动恢复已取消"))
        check("return_to_A_idle", tool.wait_status("已停止"))
        stage = "同端点自动恢复"
        # 在 A 上手动确认采样一次，再用同一端点重连验证已批准的自动恢复体验。
        tool.send_command("watch")
        check("free_daq_prompt_3", tool.wait("危险操作确认 · 默认取消"))
        tool.send("y")
        check("daq_started_3", tool.wait_status("DAQ 运行中"))
        time.sleep(0.1)
        tool.send_command("disconnect")
        check("disconnect_3", tool.wait_status("未连接"))
        check("disconnect_3_idle", tool.wait_status("已停止"))
        tool.send_command("connect")
        check("connect_A_same_endpoint", tool.wait_status(
            "已连接 127.0.0.1:%d（TCP）" % pa))
        check("same_endpoint_autoresume", tool.wait("自动恢复采样"))
        check("daq_autoresumed", tool.wait_status("DAQ 运行中"))
        stage = "最终检查"
        latest_result = tool.last_result_line()
        check("no_command_rejected",
              latest_result is not None and
              "操作正在执行" not in latest_result,
              fatal=False)

        time.sleep(0.5)
        raw = tool.raw()
        tsan = (b"ThreadSanitizer" in raw or b"data race" in raw
                or b"WARNING: ThreadSanitizer" in raw)
        check("no_tsan_warning", not tsan, fatal=False)
    except WiringAbort as exc:
        print("ABORT: %s" % exc, flush=True)
    except Exception as exc:
        # 非预期异常也要保留界面现场，避免只剩 CTest 的超时结论。
        failures.append("unexpected_exception")
        print("FAIL [%s] unexpected_exception: %s: %s" %
              (stage, type(exc).__name__, exc), flush=True)
        traceback.print_exc()
    finally:
        if failures:
            print("=== TRANSCRIPT TAIL ===", flush=True)
            print(tool.text()[-4000:] if tool else "(no tool)", flush=True)
        if tool is not None:
            tool.close()
        for p in slaves:
            p.terminate()
        for p in slaves:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        # 清理结束后才关闭周期转储，避免清理阶段卡住时失去线程栈线索。
        faulthandler.cancel_dump_traceback_later()

    if failures:
        print("FAILURES: " + ", ".join(failures), flush=True)
        return 1
    print("ALL PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
