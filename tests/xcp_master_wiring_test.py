#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""B2/B3 端到端接线测试：复用 xcp_slave_demo 双实例驱动 xcp_master 终端工具。

验证两件事：
  * B2（自动恢复端点指纹）：断开后切到不同端点再 connect，必须取消自动恢复
    并要求重新 watch 确认；切回原端点再 connect 才允许自动恢复采样。
  * B1（标定视图刷新线程安全）：在命令 worker 线程上反复 calmark/calunmark，
    与 UI 线程渲染并发；在 ThreadSanitizer 构建下不得出现数据竞争告警。

本测试需要伪终端（pty）。在禁止分配 pty 的环境（如部分沙箱）或 Windows 上
以退出码 77 跳过（CTest SKIP_RETURN_CODE=77），不做假通过。

注意：本脚本在 DSH 工作沙箱内无法本机验证（/dev/ptmx 被拒），仅在允许 pty 的
Linux CI 上真正执行；详见 code-plan 对应记录的「CI 待首跑」说明。
"""
import argparse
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

SKIP = 77
ANSI = re.compile(
    rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b\][^\x07]*\x07|\x1b[()][0-9A-B]|\x1b[=>]|\r")
OBSERVE = "xcp_slave_demo::meas_fast.input"
CAL_SYMBOL = "xcp_slave_demo::cal.basic.real_32"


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

    def raw(self):
        with self.lock:
            return bytes(self.buf)

    def send(self, s):
        os.write(self.master, s.encode())

    def wait(self, marker, timeout=20.0):
        end = time.time() + timeout
        while time.time() < end:
            if marker in self.text():
                return True
            time.sleep(0.1)
        return False

    def close(self):
        self.alive = False
        try:
            self.send("quit\r")
        except OSError:
            pass
        try:
            os.kill(self.pid, signal.SIGTERM)
        except OSError:
            pass
        try:
            os.waitpid(self.pid, 0)
        except OSError:
            pass
        try:
            os.close(self.master)
        except OSError:
            pass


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

    pa, pb = reserve_port(), reserve_port()
    tmp = tempfile.mkdtemp(prefix="xcp_wiring_")
    a2l = os.path.join(tmp, "xcp_slave_demo.a2l")
    slaves = []
    tool = None
    failures = []

    def check(name, ok):
        print(("PASS " if ok else "FAIL ") + name)
        if not ok:
            failures.append(name)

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

        time.sleep(1.5)
        tool.send("connect\r")
        check("connect_A", tool.wait("已连接"))
        tool.send("watch\r")
        check("free_daq_prompt_1", tool.wait("FREE_DAQ"))
        tool.send("Y")
        check("daq_started_1", tool.wait("DAQ 已启动"))

        # B1 压力：命令 worker 线程上反复登记/取消标定，触发跨线程视图刷新。
        for _ in range(8):
            tool.send("calmark %s\r" % CAL_SYMBOL)
            time.sleep(0.12)
            tool.send("calunmark %s\r" % CAL_SYMBOL)
            time.sleep(0.12)

        tool.send("disconnect\r")
        check("disconnect_1", tool.wait("未连接"))
        tool.send("endpoint 127.0.0.1 %d\r" % pb)
        tool.send("endpoint\r")
        check("pending_endpoint_B", tool.wait("待生效端点: 127.0.0.1:%d" % pb))
        tool.send("connect\r")
        check("cross_endpoint_cancel", tool.wait("自动恢复已取消"))
        # 跨端点不得自动恢复采样。
        tail = tool.text()
        check("cross_no_autoresume", "自动恢复采样" not in tail.split(
            "待生效端点: 127.0.0.1:%d" % pb)[-1])
        # 必须重新手动确认 FREE_DAQ。
        tool.send("watch\r")
        check("free_daq_prompt_2", tool.wait("FREE_DAQ"))
        tool.send("Y")
        check("daq_started_2", tool.wait("DAQ 已启动"))

        tool.send("disconnect\r")
        check("disconnect_2", tool.wait("未连接"))
        tool.send("endpoint 127.0.0.1 %d\r" % pa)
        tool.send("endpoint\r")
        check("pending_endpoint_A", tool.wait("待生效端点: 127.0.0.1:%d" % pa))
        tool.send("connect\r")
        check("same_endpoint_autoresume", tool.wait("自动恢复采样"))

        time.sleep(0.5)
        raw = tool.raw()
        tsan = (b"ThreadSanitizer" in raw or b"data race" in raw
                or b"WARNING: ThreadSanitizer" in raw)
        check("no_tsan_warning", not tsan)
    finally:
        if tool is not None:
            tool.close()
        for p in slaves:
            p.terminate()
        for p in slaves:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()

    if failures:
        print("=== TRANSCRIPT TAIL ===")
        print(tool.text()[-4000:] if tool else "(no tool)")
        print("FAILURES: " + ", ".join(failures))
        return 1
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
