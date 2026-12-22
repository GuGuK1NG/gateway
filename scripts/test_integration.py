#!/usr/bin/env python3
"""端到端整合测试：CAN 采集 -> DBC 解码 -> TCP 分发

用法：
    python3 scripts/test_integration.py

前提：
    1. vcan0 已创建：  sudo ./scripts/setup_vcan.sh
    2. gateway 已编译： cmake --build ~/build/debug -j4
    3. demo 支持 --tcp-port（本次要实现的功能）

测试内容：
    场景 1  单客户端能持续收到解码后的文本帧
    场景 2  两个客户端同时收到同样的数据（一对多分发）
    场景 3  一个客户端断开后，另一个不受影响
"""

import os
import re
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.expanduser("~/build/debug/app/demo_can_gateway")
DBC = os.path.join(ROOT, "tests", "data", "sample.dbc")
IFACE = "vcan0"

# 一行文本的形状：0x3E8 EngineSpeed=1165.00rpm CoolantTemp=-60.00degC
LINE_RE = re.compile(r"^0x[0-9A-F]{3}( \w+=-?\d+\.\d+\S*)+$")

failures = []


def check(cond, msg):
    if cond:
        print("  [ OK ] " + msg)
    else:
        print("  [FAIL] " + msg)
        failures.append(msg)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def recv_frame(sock):
    """读一帧：4 字节大端长度 + payload"""
    head = recv_exact(sock, 4)
    if head is None:
        return None
    length = int.from_bytes(head, "big")
    if length == 0:
        return b""
    if length > (1 << 20):
        return None
    return recv_exact(sock, length)


def read_lines(sock, count, timeout=5.0):
    """收 count 行，返回 (解析出的行列表, 是否有格式错误)"""
    sock.settimeout(timeout)
    lines = []
    bad = []
    try:
        while len(lines) < count:
            payload = recv_frame(sock)
            if payload is None:
                break
            text = payload.decode("utf-8", errors="replace").strip()
            if LINE_RE.match(text):
                lines.append(text)
            else:
                bad.append(text)
    except socket.timeout:
        pass
    return lines, bad


def start_gateway(port, seconds):
    proc = subprocess.Popen(
        [BIN, "--iface", IFACE, "--dbc", DBC, "--simulate",
         "--tcp-port", str(port), "--duration", str(seconds)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    return proc


def wait_port(port, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.2)
            return s
        except OSError:
            time.sleep(0.05)
    return None


def scenario_single_client():
    print("\n[场景 1] 单客户端持续接收")
    port = free_port()
    proc = start_gateway(port, 20)
    try:
        sock = wait_port(port)
        if sock is None:
            check(False, "TCP 端口没有起来（--tcp-port 还没实现？）")
            return
        lines, bad = read_lines(sock, 30, timeout=5.0)
        check(len(lines) >= 20, "收到至少 20 帧（实际 %d）" % len(lines))
        check(len(bad) == 0, "没有格式错误的帧（实际 %d）" % len(bad))
        if lines:
            joined = " ".join(lines)
            check("EngineSpeed" in joined, "含 EngineSpeed")
            check("WheelSpeed" in joined, "含 WheelSpeed")
            print("        样例: " + lines[0])
        sock.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


def scenario_two_clients():
    print("\n[场景 2] 两个客户端同时接收")
    port = free_port()
    proc = start_gateway(port, 20)
    try:
        a = wait_port(port)
        b = wait_port(port)
        if a is None or b is None:
            check(False, "TCP 端口没有起来")
            return
        la, _ = read_lines(a, 10, timeout=5.0)
        lb, _ = read_lines(b, 10, timeout=5.0)
        check(len(la) >= 8, "客户端 A 收到 ≥8 帧（实际 %d）" % len(la))
        check(len(lb) >= 8, "客户端 B 收到 ≥8 帧（实际 %d）" % len(lb))
        a.close()
        b.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


def scenario_one_leaves():
    print("\n[场景 3] 一个客户端断开，另一个不受影响")
    port = free_port()
    proc = start_gateway(port, 20)
    try:
        a = wait_port(port)
        b = wait_port(port)
        if a is None or b is None:
            check(False, "TCP 端口没有起来")
            return
        read_lines(a, 5, timeout=3.0)
        read_lines(b, 5, timeout=3.0)
        a.close()  # A 直接断开（模拟慢客户端/掉线）
        time.sleep(0.3)
        more, bad = read_lines(b, 10, timeout=5.0)
        check(len(more) >= 5, "B 在 A 断开后仍能收到（实际 %d）" % len(more))
        check(len(bad) == 0, "B 收到的帧格式正常")
        b.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    if not os.path.exists(BIN):
        print("找不到 %s，先编译：cmake --build ~/build/debug -j4" % BIN)
        return 1
    if os.system("ip link show %s >/dev/null 2>&1" % IFACE) != 0:
        print("找不到 %s，先执行：sudo ./scripts/setup_vcan.sh" % IFACE)
        return 1

    scenario_single_client()
    scenario_two_clients()
    scenario_one_leaves()

    print("\n" + "=" * 50)
    if failures:
        print("失败 %d 项" % len(failures))
        for f in failures:
            print("  - " + f)
        return 1
    print("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())