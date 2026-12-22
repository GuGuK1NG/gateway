#!/usr/bin/env python3
"""SOME/IP over TCP 端到端测试（M3.2.7c，对应 docs/M3.2.7 §1 A29–A44）。

用法：
    python3 scripts/test_someip_e2e.py                 # 跑全部场景
    python3 scripts/test_someip_e2e.py golden errors   # 只跑指定场景
    python3 scripts/test_someip_e2e.py --list

前提：
    1. vcan0 已创建：sudo ./scripts/setup_vcan.sh
    2. 已编译：cmake --build ~/build/debug -j4
    3. 有 cansend（can-utils）
    4. demo 支持 A29 的 CLI（--iface/--dbc/--tcp-port/--simulate/--static-subscribe/--duration）

场景：
    golden    A30/A39/A40/A41(关)：NotReady → cansend → 金标 payload；无静态订阅时无通知
    events    A29/A31/A41/A46：--simulate --static-subscribe，双客户端收通知 + RESPONSE 交错、
              周期/头字段/数值范围、一个断开另一个继续、[stats] 打印
    framing   A32/A33/A34/A42：半包/粘包/坏内容跳过/错误码/非法 Length 断连且不影响另一客户端
    exit      A43：--duration 到期与 SIGTERM 都返回 0、5s 内退出

说明：
  * 客户端按 SOME/IP Length 分帧（无 4 字节长度前缀，TcpServer Raw 模式）；
  * 默认 demo 二进制：~/build/debug/app/demo_someip_gateway（可用 GATEWAY_SOMEIP_BIN 覆盖）；
  * 配置周期按 D3：EngineData 20ms、VehicleStatus 50ms（demo 应使用同一配置）。
"""

from __future__ import annotations

import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))

from someip_client import (  # noqa: E402
    ConnectionClosed,
    MSG_ERROR,
    MSG_NOTIFICATION,
    MSG_REQUEST,
    MSG_RESPONSE,
    RC_NOT_READY,
    RC_OK,
    SomeIpClient,
    build_request,
    format_message,
    parse_header,
)

ROOT = SCRIPT_DIR.parent
BIN = os.environ.get(
    "GATEWAY_SOMEIP_BIN",
    os.path.expanduser("~/build/debug/app/demo_someip_gateway"),
)
DBC = str(ROOT / "tests" / "data" / "sample.dbc")
IFACE = os.environ.get("GATEWAY_VCAN", "vcan0")

SERVICE = 0x1234
METHOD_ENGINE = 0x0001
METHOD_VEHICLE = 0x0002
EVENT_ENGINE = 0x8001
EVENT_VEHICLE = 0x8002

ENGINE_GOLDEN = bytes.fromhex("44 91 A0 00 C2 70 00 00")
VEHICLE_GOLDEN = bytes.fromhex("42 3A 66 66 01")

# D3 配置周期（demo 必须用同一组周期；E2E 用 0.5x–2x 容差）
ENGINE_PERIOD = 0.020
VEHICLE_PERIOD = 0.050

# demo 内置模拟器（复用 demo_can_gateway::run_simulator）的取值范围
ENGINE_RPM_RANGE = (0.0, 1500.0)     # raw 0..5950 * 0.25
ENGINE_TEMP_RANGE = (-60.0, 59.0)    # raw -20..99 + (-40)
VEHICLE_SPEED_RANGE = (0.0, 250.0)   # raw 0..24980 * 0.01
VEHICLE_BRAKE_RANGE = (0, 1)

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


def wait_port(port, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.2)
            s.close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


class Gateway:
    """启动一个 demo 进程；stdout/stderr 写入临时日志，退出时清理。"""

    def __init__(self, port, *extra, duration=20):
        self.port = port
        self.extra = list(extra)
        self.duration = duration
        self.proc = None
        self.log_path = None
        self._log = None

    def start(self):
        self._log = tempfile.NamedTemporaryFile(
            prefix="gw_someip_%d_" % self.port, suffix=".log", delete=False
        )
        self.log_path = self._log.name
        args = [
            BIN,
            "--iface", IFACE,
            "--dbc", DBC,
            "--tcp-port", str(self.port),
            "--duration", str(self.duration),
            *self.extra,
        ]
        self._log.write(("CMD: " + " ".join(args) + "\n").encode())
        self._log.flush()
        self.proc = subprocess.Popen(
            args, stdout=self._log, stderr=subprocess.STDOUT,
        )
        return self

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self, timeout=5.0):
        """SIGTERM 后等待退出；返回 (returncode, timed_out)。"""
        if self.proc is None:
            return (None, False)
        timed_out = False
        if self.proc.poll() is None:
            try:
                self.proc.send_signal(signal.SIGTERM)
            except ProcessLookupError:
                pass
        try:
            rc = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            self.proc.kill()
            try:
                rc = self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                rc = None
        if self._log is not None:
            try:
                self._log.close()
            except OSError:
                pass
        return (rc, timed_out)

    def log_text(self):
        if self.log_path is None:
            return ""
        try:
            return Path(self.log_path).read_text(encoding="utf-8", errors="replace")
        except OSError:
            return ""

    def cleanup(self):
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.kill()
                self.proc.wait(timeout=2)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                pass
        if self._log is not None:
            try:
                self._log.close()
            except OSError:
                pass
        if self.log_path is not None:
            try:
                os.unlink(self.log_path)
            except OSError:
                pass


def cansend(frame: str):
    proc = subprocess.run(
        ["cansend", IFACE, frame], capture_output=True, text=True, timeout=3
    )
    if proc.returncode != 0:
        raise RuntimeError(
            "cansend %s 失败（rc=%d）：%s" % (frame, proc.returncode, proc.stderr.strip())
        )


def collect_messages(client: SomeIpClient, duration: float):
    """在 duration 秒内收集 (monotonic_time, message)；超时返回已收到的。"""
    out = []
    deadline = time.monotonic() + duration
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        msg = client.recv_message(remaining)
        if msg is None:
            break
        out.append((time.monotonic(), msg))
    return out


def mean_gap(timestamps):
    if len(timestamps) < 2:
        return None
    gaps = [b - a for a, b in zip(timestamps, timestamps[1:])]
    return sum(gaps) / len(gaps)


def split_events(msgs):
    eng = [(t, m) for t, m in msgs if m.message_type == MSG_NOTIFICATION
           and m.service == SERVICE and m.method == EVENT_ENGINE]
    veh = [(t, m) for t, m in msgs if m.message_type == MSG_NOTIFICATION
           and m.service == SERVICE and m.method == EVENT_VEHICLE]
    return eng, veh


# ===========================================================================
#  场景 1：确定性 E2E（A30/A39/A40/A41-off）
# ===========================================================================
def scenario_golden():
    print("\n[场景 1] 确定性：NotReady → cansend → 金标 payload（A30/A39/A40/A41-off）")
    port = free_port()
    gw = Gateway(port, duration=20).start()
    try:
        if not wait_port(port):
            check(False, "TCP 端口 %d 没有起来" % port)
            return
        with SomeIpClient("127.0.0.1", port) as c:
            notes = []

            # (1) 没有 CAN 数据：GetEngineData / GetVehicleStatus 都 NotReady
            req = c.request(SERVICE, METHOD_ENGINE)
            resp = c.wait_response(req, timeout=2.0, notifications=notes)
            check(resp is not None, "首次 GetEngineData 收到响应")
            if resp is not None:
                check(resp.message_type == MSG_RESPONSE, "响应类型 = RESPONSE")
                check(resp.return_code == RC_NOT_READY, "首次 GetEngineData = NotReady")
                check(resp.payload == b"", "NotReady 的 payload 为空")
                check(resp.client == req.client and resp.session == req.session,
                      "Request ID 原样回显")
                check(resp.interface_version == 1, "interface_version = 1")
                check(resp.length == 8 + len(resp.payload),
                      "Length == 8 + payload（A39；没有 4 字节长度前缀）")

            req = c.request(SERVICE, METHOD_VEHICLE)
            resp = c.wait_response(req, timeout=2.0, notifications=notes)
            check(resp is not None and resp.return_code == RC_NOT_READY,
                  "首次 GetVehicleStatus = NotReady")

            # (2) cansend EngineData 帧：只让 GetEngineData 就绪
            cansend("3E8#3412EC0000000000")
            time.sleep(0.5)  # > 1 个 20ms 周期 + 采集/调度抖动

            req = c.request(SERVICE, METHOD_ENGINE)
            resp = c.wait_response(req, timeout=2.0, notifications=notes)
            check(resp is not None, "cansend 后 GetEngineData 收到响应")
            if resp is not None:
                check(resp.message_type == MSG_RESPONSE and resp.return_code == RC_OK,
                      "GetEngineData = RESPONSE + Ok")
                check(resp.payload == ENGINE_GOLDEN,
                      "EngineData payload 逐字节等于 44 91 A0 00 C2 70 00 00")
                check(resp.length == 8 + len(resp.payload) == 16,
                      "RESPONSE Length == 16（8 字节 payload）")

            req = c.request(SERVICE, METHOD_VEHICLE)
            resp = c.wait_response(req, timeout=2.0, notifications=notes)
            check(resp is not None and resp.return_code == RC_NOT_READY,
                  "VehicleStatus 仍 NotReady（没有收到 0x400 帧）")

            # (3) cansend VehicleStatus 帧
            cansend("400#1234100000000000")
            time.sleep(0.5)

            req = c.request(SERVICE, METHOD_VEHICLE)
            resp = c.wait_response(req, timeout=2.0, notifications=notes)
            check(resp is not None, "cansend 后 GetVehicleStatus 收到响应")
            if resp is not None:
                check(resp.message_type == MSG_RESPONSE and resp.return_code == RC_OK,
                      "GetVehicleStatus = RESPONSE + Ok")
                check(resp.payload == VEHICLE_GOLDEN,
                      "VehicleStatus payload 逐字节等于 42 3A 66 66 01")

            # 未打开 --static-subscribe：整个场景不应收到 NOTIFICATION
            check(len(notes) == 0,
                  "未开 --static-subscribe：只收 RESPONSE，没有 NOTIFICATION（A41-off）")
    finally:
        rc, timed_out = gw.stop()
        if timed_out:
            check(False, "场景 1 结束时 demo 未在 5s 内退出（SIGTERM）")
        gw.cleanup()


# ===========================================================================
#  场景 2：--simulate --static-subscribe（A29/A31/A41/A46）
# ===========================================================================
def check_notification_headers_and_ranges(prefix, eng, veh):
    """检查一个客户端收到的全部通知的头字段、payload 长度、数值范围与周期。"""
    all_msgs = [m for _, m in eng] + [m for _, m in veh]
    check(len(eng) > 0, "%s 收到 EngineData NOTIFICATION（%d 条）" % (prefix, len(eng)))
    check(len(veh) > 0, "%s 收到 VehicleStatus NOTIFICATION（%d 条）" % (prefix, len(veh)))
    if not eng or not veh:
        return

    eng_ok = True
    for _, m in eng:
        if not (m.service == SERVICE and m.method == EVENT_ENGINE
                and m.message_type == MSG_NOTIFICATION
                and m.client == 0 and m.session == 0
                and m.protocol_version == 1 and m.interface_version == 1
                and len(m.payload) == 8
                and m.length == 8 + len(m.payload)):
            eng_ok = False
            break
        rpm, coolant = struct.unpack(">ff", m.payload)
        if not (ENGINE_RPM_RANGE[0] <= rpm <= ENGINE_RPM_RANGE[1]
                and ENGINE_TEMP_RANGE[0] <= coolant <= ENGINE_TEMP_RANGE[1]):
            eng_ok = False
            break
    check(eng_ok, "%s EngineData 通知：头字段正确（client=0/session=0/iface=1）、payload 8B、数值在模拟范围内"
          % prefix)

    veh_ok = True
    for _, m in veh:
        if not (m.service == SERVICE and m.method == EVENT_VEHICLE
                and m.message_type == MSG_NOTIFICATION
                and m.client == 0 and m.session == 0
                and m.protocol_version == 1 and m.interface_version == 1
                and len(m.payload) == 5
                and m.length == 8 + len(m.payload)):
            veh_ok = False
            break
        speed, brake = struct.unpack(">fB", m.payload)
        if not (VEHICLE_SPEED_RANGE[0] <= speed <= VEHICLE_SPEED_RANGE[1]
                and brake in (0, 1)):
            veh_ok = False
            break
    check(veh_ok, "%s VehicleStatus 通知：头字段正确、payload 5B、数值在模拟范围内" % prefix)

    # 周期≈配置周期（0.5x–2x 容差；首条之前的启动抖动不计入均值）
    eng_mean = mean_gap([t for t, _ in eng])
    veh_mean = mean_gap([t for t, _ in veh])
    if eng_mean is not None:
        check(0.5 * ENGINE_PERIOD <= eng_mean <= 2.0 * ENGINE_PERIOD,
              "%s EngineData 平均间隔 %.1fms ≈ 配置 %.0fms"
              % (prefix, eng_mean * 1000.0, ENGINE_PERIOD * 1000.0))
    if veh_mean is not None:
        check(0.5 * VEHICLE_PERIOD <= veh_mean <= 2.0 * VEHICLE_PERIOD,
              "%s VehicleStatus 平均间隔 %.1fms ≈ 配置 %.0fms"
              % (prefix, veh_mean * 1000.0, VEHICLE_PERIOD * 1000.0))

    # 不需要用 all_msgs 的其它断言；保留变量避免误用
    _ = all_msgs


def scenario_events():
    print("\n[场景 2] --simulate --static-subscribe：通知+响应交错、双客户端、断连隔离（A29/A31/A41/A46）")
    port = free_port()
    gw = Gateway(port, "--simulate", "--static-subscribe", duration=20).start()
    try:
        if not wait_port(port):
            check(False, "TCP 端口 %d 没有起来" % port)
            return

        a = SomeIpClient("127.0.0.1", port)
        b = SomeIpClient("127.0.0.1", port)
        a.connect()
        b.connect()
        try:
            time.sleep(0.3)  # 让模拟器/CAN 采集/首轮 tick 跑起来，latest 就绪

            # A 发请求，同时继续读 2s：RESPONSE 与 NOTIFICATION 会在同一连接上交错到达。
            # 两个客户端必须**并发**读：如果先读 A 再读 B，B 的通知在 socket 缓冲区里排队，
            # 读出来的时间戳会被压缩，周期断言会假失败。
            req = a.request(SERVICE, METHOD_ENGINE)
            results = {}

            def _collect(name, client):
                results[name] = collect_messages(client, 2.0)

            ta = threading.Thread(target=_collect, args=("A", a))
            tb = threading.Thread(target=_collect, args=("B", b))
            ta.start()
            tb.start()
            ta.join()
            tb.join()
            a_msgs = results.get("A", [])
            b_msgs = results.get("B", [])

            a_eng, a_veh = split_events(a_msgs)
            b_eng, b_veh = split_events(b_msgs)

            a_resp = [m for _, m in a_msgs
                      if m.client == req.client and m.session == req.session]
            check(len(a_resp) == 1, "A 收到 1 条匹配的 RESPONSE（与 NOTIFICATION 交错）")
            if a_resp:
                r = a_resp[0]
                check(r.message_type == MSG_RESPONSE and r.return_code == RC_OK,
                      "A 的 RESPONSE = Ok（latest 已在 0.3s 内发布）")
                # --simulate 下 payload 是模拟器的变化值（不是确定性金标）；
                # 只能断言：是最近一次已发布值（出现在收到的 EngineData 通知里）、长度 8、数值在范围内。
                # 注：latest 的精确性（新 CAN 已到但未发布时仍返回旧值）由 test_gateway_core 的
                # latest_methods / A25 用例钉死；这里只做 membership 一致性检查。
                eng_payloads = {m.payload for _, m in a_eng}
                check(r.payload in eng_payloads,
                      "A 的 GetEngineData RESPONSE payload 等于某条已收到的 EngineData 通知")
                resp_ok = len(r.payload) == 8
                if resp_ok:
                    rpm, coolant = struct.unpack(">ff", r.payload)
                    resp_ok = (ENGINE_RPM_RANGE[0] <= rpm <= ENGINE_RPM_RANGE[1]
                               and ENGINE_TEMP_RANGE[0] <= coolant <= ENGINE_TEMP_RANGE[1])
                check(resp_ok, "A 的 GetEngineData RESPONSE payload 长度 8、数值在模拟范围内")
            check(len([m for _, m in a_msgs if m.message_type == MSG_NOTIFICATION]) > 0,
                  "A 在收到 RESPONSE 的同时也收到 NOTIFICATION")

            check_notification_headers_and_ranges("A", a_eng, a_veh)
            check_notification_headers_and_ranges("B", b_eng, b_veh)
            check(len(b_eng) > 0 and len(b_veh) > 0,
                  "两个客户端都收到两个事件（A41：静态订阅对已连接客户端生效）")

            # A 断开后，B 继续收到通知
            a.close()
            time.sleep(0.2)
            after = collect_messages(b, 1.0)
            after_eng, after_veh = split_events(after)
            check(len(after_eng) > 0 and len(after_veh) > 0,
                  "A 断开后 B 仍持续收到两个事件（A41）")
        finally:
            a.close()
            b.close()

        # A29：每秒打印统计；运行 >2s 后日志里应至少有一条 [stats]
        log = gw.log_text()
        check("[stats]" in log, "demo 每秒打印 [stats] 统计行（A29）")
    finally:
        rc, timed_out = gw.stop()
        if timed_out:
            check(False, "场景 2 结束时 demo 未在 5s 内退出（SIGTERM）")
        gw.cleanup()


# ===========================================================================
#  场景 3：分帧 / 错误 / 清理（A32/A33/A34/A42）
# ===========================================================================
def scenario_framing():
    print("\n[场景 3] 半包/粘包/坏内容/错误码/非法 Length 断连（A32/A33/A34/A42）")
    port = free_port()
    gw = Gateway(port, duration=20).start()
    try:
        if not wait_port(port):
            check(False, "TCP 端口 %d 没有起来" % port)
            return

        a = SomeIpClient("127.0.0.1", port)
        b = SomeIpClient("127.0.0.1", port)
        a.connect()
        b.connect()
        try:
            # (1) A 半包期间，B 的完整请求不受影响；A 补齐后拿到自己的响应
            raw_a = build_request(SERVICE, METHOD_ENGINE, client=0x0011, session=0x101)
            half = len(raw_a) // 2
            a.send_raw(raw_a[:half])
            time.sleep(0.05)

            req_b = b.request(SERVICE, METHOD_ENGINE, session=0x202)
            resp_b = b.wait_response(req_b, timeout=2.0)
            check(resp_b is not None and resp_b.client == 0x0011 and resp_b.session == 0x202,
                  "A 半包期间 B 正常拿到自己的 RESPONSE（两个客户端互不影响）")
            check(a.recv_message(timeout=0.15) is None,
                  "A 的半包还没有产生响应")

            a.send_raw(raw_a[half:])
            expected_a = parse_header(raw_a[:16])
            resp_a = a.wait_response(expected_a, timeout=2.0)
            check(resp_a is not None and resp_a.session == 0x101
                  and resp_a.return_code == RC_NOT_READY,
                  "A 补齐剩余半包后收到 RESPONSE（半包由 Framer 拼帧）")

            # (2) 两个 REQUEST 一次 write → 按序两个 RESPONSE
            a.send_raw(
                build_request(SERVICE, METHOD_ENGINE, session=0x301)
                + build_request(SERVICE, METHOD_VEHICLE, session=0x302)
            )
            r1 = a.recv_message(timeout=2.0)
            r2 = a.recv_message(timeout=2.0)
            check(r1 is not None and r2 is not None
                  and r1.session == 0x301 and r2.session == 0x302
                  and r1.message_type == MSG_RESPONSE and r2.message_type == MSG_RESPONSE,
                  "两个 REQUEST 一次 write → 按序两个 RESPONSE（粘包）")

            # (3) 坏内容（协议版本错）与合法请求同一批到达：跳过坏的，响应好的
            bad = bytearray(build_request(SERVICE, METHOD_ENGINE, session=0x401))
            bad[12] = 0x02  # protocol_version
            good = build_request(SERVICE, METHOD_ENGINE, session=0x402)
            a.send_raw(bytes(bad) + good)
            r = a.recv_message(timeout=2.0)
            check(r is not None and r.session == 0x402 and r.return_code == RC_NOT_READY,
                  "内容非法帧被 Framer 跳过，同批合法请求照常 RESPONSE（A42）")
            check(a.recv_message(timeout=0.2) is None, "没有为坏内容帧额外回包")

            # (4) 错误码
            req = a.request(0x9999, 0x0001)
            resp = a.wait_response(req, timeout=2.0)
            check(resp is not None and resp.message_type == MSG_ERROR
                  and resp.return_code == 0x02 and resp.session == req.session,
                  "未知服务 → ERROR / UnknownService（A34）")

            req = a.request(SERVICE, 0x0009)
            resp = a.wait_response(req, timeout=2.0)
            check(resp is not None and resp.message_type == MSG_ERROR
                  and resp.return_code == 0x03,
                  "未知方法 → ERROR / UnknownMethod（A34）")

            req = a.request(SERVICE, METHOD_ENGINE, interface_version=2)
            resp = a.wait_response(req, timeout=2.0)
            check(resp is not None and resp.message_type == MSG_ERROR
                  and resp.return_code == 0x08 and resp.interface_version == 2,
                  "接口版本不符 → ERROR / WrongInterfaceVersion（回显版本 2）（A34）")

            # (5) 非法 Length → 只关闭 B；A 不受影响
            bad_len = struct.pack(
                ">HHIHHBBBB", SERVICE, EVENT_ENGINE, 0xFFFFFFFF,
                0, 0, 1, 1, MSG_NOTIFICATION, 0,
            )
            b.send_raw(bad_len)
            closed = False
            try:
                b.sock.settimeout(2.0)
                data = b.sock.recv(1)
                closed = (data == b"")
            except (ConnectionResetError, BrokenPipeError, OSError):
                closed = True
            except socket.timeout:
                closed = False
            check(closed, "非法 Length 后服务端关闭 B 的连接（A33）")

            req = a.request(SERVICE, METHOD_ENGINE)
            resp = a.wait_response(req, timeout=2.0)
            check(resp is not None and resp.message_type == MSG_RESPONSE,
                  "B 被关闭后 A 仍可正常请求（连接隔离）")
        finally:
            a.close()
            b.close()
    finally:
        rc, timed_out = gw.stop()
        if timed_out:
            check(False, "场景 3 结束时 demo 未在 5s 内退出（SIGTERM）")
        gw.cleanup()


# ===========================================================================
#  场景 4：干净退出（A43）
# ===========================================================================
def scenario_exit():
    print("\n[场景 4] 干净退出：--duration 到期与 SIGTERM（A43）")

    # --duration 2：自动到期，返回 0
    port = free_port()
    gw = Gateway(port, duration=2).start()
    try:
        try:
            rc = gw.proc.wait(timeout=6.0)
            check(rc == 0, "--duration 2 到期后进程返回 0（实际 %r）" % (rc,))
        except subprocess.TimeoutExpired:
            check(False, "--duration 2 到期后 6s 内未退出")
    finally:
        gw.cleanup()

    # SIGTERM：运行中收到 SIGTERM 也应返回 0，5s 内退出
    port = free_port()
    gw = Gateway(port, duration=0).start()
    try:
        if not wait_port(port):
            check(False, "SIGTERM 场景端口没有起来")
        else:
            gw.proc.send_signal(signal.SIGTERM)
            try:
                rc = gw.proc.wait(timeout=5.0)
                check(rc == 0, "SIGTERM 后 5s 内退出且返回 0（实际 %r）" % (rc,))
            except subprocess.TimeoutExpired:
                check(False, "SIGTERM 后 5s 内未退出（可能 hang）")
    finally:
        gw.cleanup()


SCENARIOS = {
    "golden": scenario_golden,
    "events": scenario_events,
    "framing": scenario_framing,
    "exit": scenario_exit,
}


def preflight():
    problems = []
    if not os.path.exists(BIN):
        problems.append("找不到 demo：%s\n    先编译：cmake --build ~/build/debug -j4" % BIN)
    if shutil.which("cansend") is None:
        problems.append("找不到 cansend（安装 can-utils：sudo apt install can-utils）")
    if os.system("ip link show %s >/dev/null 2>&1" % IFACE) != 0:
        problems.append("找不到 %s\n    先建 vcan：sudo ./scripts/setup_vcan.sh" % IFACE)
    return problems


def main(argv):
    if "--list" in argv:
        print("场景：" + ", ".join(SCENARIOS))
        return 0
    names = [a for a in argv if not a.startswith("-")]
    if not names:
        names = list(SCENARIOS)
    unknown = [n for n in names if n not in SCENARIOS]
    if unknown:
        print("未知场景：%s（可用：%s）" % (", ".join(unknown), ", ".join(SCENARIOS)))
        return 2

    problems = preflight()
    if problems:
        print("E2E 前置条件不满足：")
        for p in problems:
            print("  - " + p)
        return 1

    for name in names:
        try:
            SCENARIOS[name]()
        except Exception as exc:  # noqa: BLE001
            print("  [FAIL] 场景 %s 异常：%r" % (name, exc))
            failures.append("场景 %s 异常：%r" % (name, exc))
            traceback.print_exc()

    print("\n" + "=" * 60)
    if failures:
        print("失败 %d 项：" % len(failures))
        for f in failures:
            print("  - " + f)
        return 1
    print("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
