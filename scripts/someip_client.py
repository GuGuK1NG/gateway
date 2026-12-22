#!/usr/bin/env python3
"""SOME/IP over TCP 最小客户端（无 4 字节长度前缀，按 SOME/IP Length 分帧）。

用途：
  - `test_someip_e2e.py` 复用这里的帧编解码/客户端类；
  - 手工调试 / `capture_someip.sh` 用它发一条 REQUEST 并收通知。

用法：
    # 连到 demo，发 GetEngineData，等 RESPONSE 后退出
    python3 scripts/someip_client.py --port 30501 --method 0x0001

    # 发请求后继续听 2 秒（收 NOTIFICATION），最后打印统计
    python3 scripts/someip_client.py --port 30501 --method 0x0001 --listen 2

协议要点（与 core/someip 一致）：
  * 16 字节头，大端：ServiceID(2) MethodID(2) Length(4) ClientID(2) SessionID(2)
    ProtocolVersion(1) InterfaceVersion(1) MessageType(1) ReturnCode(1)
  * Length = 8 + payload 长度；TCP 上总帧长 = 8 + Length = 16 + payload
  * 没有 4 字节长度前缀（TcpServer 的 Raw 模式）
  * NOTIFICATION 的 Client ID 与 Session ID 都是 0
"""

from __future__ import annotations

import argparse
import socket
import struct
import sys
import time
from dataclasses import dataclass
from typing import Optional

HEADER_FORMAT = ">HHIHHBBBB"
HEADER_SIZE = 16
MAX_MESSAGE_SIZE = 1 << 20

PROTOCOL_VERSION = 1

MSG_REQUEST = 0x00
MSG_REQUEST_NO_RETURN = 0x01
MSG_NOTIFICATION = 0x02
MSG_RESPONSE = 0x80
MSG_ERROR = 0x81

RC_OK = 0x00
RC_NOT_READY = 0x04

TYPE_NAMES = {
    MSG_REQUEST: "REQUEST",
    MSG_REQUEST_NO_RETURN: "REQUEST_NO_RETURN",
    MSG_NOTIFICATION: "NOTIFICATION",
    MSG_RESPONSE: "RESPONSE",
    MSG_ERROR: "ERROR",
}

RETURN_CODE_NAMES = {
    0x00: "Ok",
    0x01: "NotOk",
    0x02: "UnknownService",
    0x03: "UnknownMethod",
    0x04: "NotReady",
    0x05: "NotReachable",
    0x06: "Timeout",
    0x07: "WrongProtocolVersion",
    0x08: "WrongInterfaceVersion",
    0x09: "MalformedMessage",
    0x0A: "WrongMessageType",
}


class FrameError(Exception):
    """报文头或 Length 非法。"""


class ConnectionClosed(Exception):
    """对端关闭了连接。"""


@dataclass
class SomeIpMessage:
    service: int
    method: int
    length: int
    client: int
    session: int
    protocol_version: int
    interface_version: int
    message_type: int
    return_code: int
    payload: bytes

    @property
    def message_id(self) -> int:
        return (self.service << 16) | self.method

    @property
    def request_id(self) -> int:
        return (self.client << 16) | self.session

    @property
    def type_name(self) -> str:
        return TYPE_NAMES.get(self.message_type, "0x%02X" % self.message_type)

    @property
    def return_code_name(self) -> str:
        return RETURN_CODE_NAMES.get(self.return_code, "0x%02X" % self.return_code)

    def __str__(self) -> str:
        return format_message(self)


def build_message(
    service: int,
    method: int,
    *,
    client: int = 0x0011,
    session: int = 1,
    interface_version: int = 1,
    message_type: int = MSG_REQUEST,
    protocol_version: int = PROTOCOL_VERSION,
    return_code: int = RC_OK,
    payload: bytes = b"",
) -> bytes:
    """按线上格式编码一条完整报文（16B 头 + payload，无长度前缀）。"""
    length = 8 + len(payload)
    header = struct.pack(
        HEADER_FORMAT,
        service,
        method,
        length,
        client,
        session,
        protocol_version,
        interface_version,
        message_type,
        return_code,
    )
    return header + payload


def build_request(
    service: int,
    method: int,
    *,
    client: int = 0x0011,
    session: int = 1,
    interface_version: int = 1,
    payload: bytes = b"",
) -> bytes:
    return build_message(
        service,
        method,
        client=client,
        session=session,
        interface_version=interface_version,
        message_type=MSG_REQUEST,
        payload=payload,
    )


def parse_header(raw: bytes) -> SomeIpMessage:
    if len(raw) != HEADER_SIZE:
        raise FrameError("header must be %d bytes, got %d" % (HEADER_SIZE, len(raw)))
    (service, method, length, client, session, protocol_version,
     interface_version, message_type, return_code) = struct.unpack(HEADER_FORMAT, raw)
    if length < 8:
        raise FrameError("Length=%d < 8" % length)
    if length > MAX_MESSAGE_SIZE:
        raise FrameError("Length=%d > max %d" % (length, MAX_MESSAGE_SIZE))
    return SomeIpMessage(
        service=service,
        method=method,
        length=length,
        client=client,
        session=session,
        protocol_version=protocol_version,
        interface_version=interface_version,
        message_type=message_type,
        return_code=return_code,
        payload=b"",
    )


def format_message(msg: SomeIpMessage) -> str:
    payload_hex = " ".join("%02X" % b for b in msg.payload) if msg.payload else "(empty)"
    return ("%s 0x%04X:0x%04X client=0x%04X session=%d iface=%d rc=%s len=%d payload(%d)=%s"
            % (msg.type_name, msg.service, msg.method, msg.client, msg.session,
               msg.interface_version, msg.return_code_name, msg.length,
               len(msg.payload), payload_hex))


class SomeIpClient:
    """阻塞式 SOME/IP over TCP 客户端（测试/调试用）。"""

    def __init__(self, host: str = "127.0.0.1", port: int = 30501,
                 timeout: float = 2.0, client_id: int = 0x0011):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.client_id = client_id
        self.sock: Optional[socket.socket] = None
        self._next_session = 1

    # ---- 连接 ----
    def connect(self, timeout: Optional[float] = None) -> None:
        if self.sock is not None:
            return
        self.sock = socket.create_connection(
            (self.host, self.port), timeout=self.timeout if timeout is None else timeout
        )
        self.sock.settimeout(self.timeout)

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def __enter__(self) -> "SomeIpClient":
        self.connect()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    # ---- 发送 ----
    def send_raw(self, data: bytes) -> None:
        if self.sock is None:
            self.connect()
        self.sock.sendall(data)

    def request(self, service: int, method: int, *,
                interface_version: int = 1, payload: bytes = b"",
                session: Optional[int] = None) -> SomeIpMessage:
        """发一条 REQUEST，返回这条请求的对象（用来比对 RESPONSE 的 Request ID）。"""
        if session is None:
            session = self._next_session
            self._next_session = (self._next_session % 0xFFFF) + 1
        raw = build_request(
            service, method, client=self.client_id, session=session,
            interface_version=interface_version, payload=payload,
        )
        self.send_raw(raw)
        return parse_header(raw[:HEADER_SIZE])

    # ---- 接收 ----
    def recv_message(self, timeout: Optional[float] = None) -> Optional[SomeIpMessage]:
        """读一条完整报文。

        超时返回 None 仅发生在**帧边界**（还没读到任何字节）；
        如果半条报文读到一半超时，流已经无法对齐，按 ConnectionClosed 抛错，
        避免下一次从帧中间解析导致假失败/错位。
        对端关闭 / 帧非法也抛异常。
        """
        if self.sock is None:
            self.connect()
        if timeout is None:
            timeout = self.timeout
        if timeout <= 0:
            return None
        self.sock.settimeout(timeout)

        head = b""
        try:
            while len(head) < HEADER_SIZE:
                chunk = self.sock.recv(HEADER_SIZE - len(head))
                if not chunk:
                    raise ConnectionClosed("peer closed connection")
                head += chunk
        except socket.timeout:
            if not head:
                return None
            raise ConnectionClosed(
                "timeout in the middle of a header (stream desynced)"
            ) from None

        msg = parse_header(head)
        payload_len = 8 + msg.length - HEADER_SIZE
        if payload_len > 0:
            body = b""
            try:
                while len(body) < payload_len:
                    chunk = self.sock.recv(payload_len - len(body))
                    if not chunk:
                        raise ConnectionClosed("peer closed in the middle of a message")
                    body += chunk
            except socket.timeout:
                raise ConnectionClosed(
                    "timeout in the middle of a payload (stream desynced)"
                ) from None
            msg.payload = body
        return msg

    def wait_response(self, expected: SomeIpMessage, timeout: float = 2.0,
                      notifications: Optional[list] = None) -> Optional[SomeIpMessage]:
        """等到与 expected 同 Request ID 的 RESPONSE/ERROR；收到的 NOTIFICATION 收进 notifications。"""
        if notifications is None:
            notifications = []
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            msg = self.recv_message(remaining)
            if msg is None:
                return None
            if msg.message_type == MSG_NOTIFICATION:
                notifications.append(msg)
                continue
            return msg


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="SOME/IP over TCP 客户端（无长度前缀）")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=30501)
    parser.add_argument("--service", type=lambda s: int(s, 0), default=0x1234)
    parser.add_argument("--method", type=lambda s: int(s, 0), default=0x0001)
    parser.add_argument("--interface-version", type=lambda s: int(s, 0), default=1)
    parser.add_argument("--client-id", type=lambda s: int(s, 0), default=0x0011)
    parser.add_argument("--session", type=lambda s: int(s, 0), default=1)
    parser.add_argument("--payload-hex", default="",
                        help="可选：请求 payload 的十六进制（如 0102）")
    parser.add_argument("--listen", type=float, default=0.0,
                        help="收到 RESPONSE 后继续监听多少秒（收 NOTIFICATION）；0=收完响应即退出")
    parser.add_argument("--timeout", type=float, default=2.0)
    args = parser.parse_args(argv)

    try:
        payload = bytes.fromhex(args.payload_hex.replace(" ", ""))
    except ValueError:
        print("--payload-hex 非法：%s" % args.payload_hex, file=sys.stderr)
        return 2

    client = SomeIpClient(args.host, args.port, timeout=args.timeout,
                          client_id=args.client_id)
    try:
        client.connect()
    except OSError as exc:
        print("连接 %s:%d 失败：%s" % (args.host, args.port, exc), file=sys.stderr)
        return 1

    got_response = False
    notifications = 0
    try:
        req = client.request(
            args.service, args.method, interface_version=args.interface_version,
            payload=payload, session=args.session,
        )
        print("-> " + format_message(req))
        deadline = time.monotonic() + (args.listen if args.listen > 0 else args.timeout)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            msg = client.recv_message(remaining)
            if msg is None:
                break
            print("<- " + format_message(msg))
            if msg.message_type == MSG_NOTIFICATION:
                notifications += 1
                continue
            if msg.client == req.client and msg.session == req.session:
                got_response = True
                if args.listen <= 0:
                    break
    except ConnectionClosed as exc:
        print("连接被关闭：%s" % exc, file=sys.stderr)
    finally:
        client.close()

    if not got_response:
        print("没有收到匹配的 RESPONSE/ERROR（收到 NOTIFICATION %d 条）" % notifications,
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
