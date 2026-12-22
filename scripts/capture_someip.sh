#!/usr/bin/env bash
# 抓 SOME/IP over TCP 的 pcap（loopback；M3.2.7c / A35、A44）。
#
# 默认流程（自包含）：
#   1. tcpdump 抓 `tcp port <PORT>`（默认 30501）
#   2. 启动 demo_someip_gateway --simulate --static-subscribe --tcp-port <PORT>
#   3. 用 scripts/someip_client.py 发一条 GetEngineData 并听 2s（收 RESPONSE + NOTIFICATION）
#   4. 结束 demo / tcpdump，产出 pcap；若装了 tshark 则自动校验 SOME/IP 字段
#
# 用法：
#   sudo ./scripts/capture_someip.sh
#   sudo ./scripts/capture_someip.sh --port 30501 --out docs/capture_someip.pcap
#   sudo ./scripts/capture_someip.sh --client-listen 3 --duration 8
#   sudo ./scripts/capture_someip.sh --bin "$HOME/build/debug/app/demo_someip_gateway"
#
# 注意：sudo 通常会把 HOME 重置为 /root；脚本会用 SUDO_USER 的真实 home 查找 demo，
#       也可以用 --bin 或环境变量 GATEWAY_SOMEIP_BIN 显式指定 demo 路径。
#       脚本自身要由 root 运行（tcpdump 抓 loopback 需要 CAP_NET_RAW）。
#
# 前置：
#   - vcan0 已建（sudo ./scripts/setup_vcan.sh）
#   - demo 已编译（cmake --build ~/build/debug -j4）
#   - tcpdump 可用；root 权限（或 CAP_NET_RAW）
#   - 可选：tshark（有则自动用 `-d tcp.port==<PORT>,someip` 校验 REQUEST/RESPONSE/NOTIFICATION
#     与 0x12348001/0x12348002；没有则打印 Wireshark 手动步骤）
#
# 不需要 SD：M3.2.7 是静态订阅演示模式（无 SD 部署），pcap 里没有 Offer/Subscribe 是预期。
set -euo pipefail

ORIG_ARGS=("$@")
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

USER_HOME="$HOME"
if [[ -n "${SUDO_USER:-}" ]]; then
    SUDO_HOME="$(getent passwd "$SUDO_USER" 2>/dev/null | cut -d: -f6 || true)"
    if [[ -n "$SUDO_HOME" ]]; then
        USER_HOME="$SUDO_HOME"
    fi
fi
BIN="${GATEWAY_SOMEIP_BIN:-$USER_HOME/build/debug/app/demo_someip_gateway}"
DBC="$ROOT/tests/data/sample.dbc"
CLIENT="$ROOT/scripts/someip_client.py"

PORT=30501
IFACE=lo
OUT="$ROOT/docs/capture_someip.pcap"
CLIENT_LISTEN=2
DURATION=8

usage() {
    sed -n '2,27p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --port) PORT="${2:?--port 需要一个端口}"; shift 2 ;;
        --out) OUT="${2:?--out 需要一个文件路径}"; shift 2 ;;
        --bin) BIN="${2:?--bin 需要一个 demo 路径}"; shift 2 ;;
        --iface) IFACE="${2:?--iface 需要接口名}"; shift 2 ;;
        --client-listen) CLIENT_LISTEN="${2:?--client-listen 需要秒数}"; shift 2 ;;
        --duration) DURATION="${2:?--duration 需要秒数}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "未知参数：$1（--help 看用法）" >&2; exit 2 ;;
    esac
done

if [[ $EUID -ne 0 ]]; then
    echo "tcpdump 抓包需要 root（或 CAP_NET_RAW）：请用 sudo 运行本脚本。" >&2
    printf '  sudo ' >&2
    printf '%q ' "$0" "${ORIG_ARGS[@]}" >&2
    printf '\n' >&2
    exit 1
fi

for cmd in tcpdump python3 ip; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "缺少命令：$cmd" >&2
        exit 1
    fi
done
if [[ ! -x "$BIN" ]]; then
    echo "找不到 demo：$BIN（先 cmake --build ~/build/debug -j4）" >&2
    exit 1
fi
if [[ ! -f "$DBC" ]]; then
    echo "找不到 DBC：$DBC" >&2
    exit 1
fi
if ! ip link show vcan0 >/dev/null 2>&1; then
    echo "找不到 vcan0：先执行 sudo ./scripts/setup_vcan.sh" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"

GW_PID=""
TCPDUMP_PID=""
GW_LOG="$(mktemp)"
TCPDUMP_LOG="$(mktemp)"
cleanup() {
    if [[ -n "$TCPDUMP_PID" ]] && kill -0 "$TCPDUMP_PID" 2>/dev/null; then
        kill -INT "$TCPDUMP_PID" 2>/dev/null || true
        wait "$TCPDUMP_PID" 2>/dev/null || true
    fi
    if [[ -n "$GW_PID" ]] && kill -0 "$GW_PID" 2>/dev/null; then
        kill -TERM "$GW_PID" 2>/dev/null || true
        wait "$GW_PID" 2>/dev/null || true
    fi
    rm -f "$GW_LOG" "$TCPDUMP_LOG"
}
trap cleanup EXIT

echo "[1/5] 启动 tcpdump：iface=$IFACE port=$PORT out=$OUT"
tcpdump -i "$IFACE" -s 0 -U -w "$OUT" "tcp port $PORT" >"$TCPDUMP_LOG" 2>&1 &
TCPDUMP_PID=$!
sleep 0.4
if ! kill -0 "$TCPDUMP_PID" 2>/dev/null; then
    echo "tcpdump 启动失败：" >&2
    cat "$TCPDUMP_LOG" >&2 || true
    exit 1
fi

echo "[2/5] 启动 demo（--simulate --static-subscribe）"
"$BIN" --iface vcan0 --dbc "$DBC" --tcp-port "$PORT" \
    --simulate --static-subscribe --duration 0 >"$GW_LOG" 2>&1 &
GW_PID=$!

if ! python3 - "$PORT" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
deadline = time.time() + 5.0
while time.time() < deadline:
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=0.2)
        s.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.05)
sys.exit(1)
PY
then
    echo "demo 的 TCP 端口 $PORT 没有起来；demo 日志：" >&2
    cat "$GW_LOG" >&2 || true
    exit 1
fi

sleep 0.4  # 让模拟器/首轮 tick 把 latest 准备好

echo "[3/5] 发一条 GetEngineData 并监听 ${CLIENT_LISTEN}s（应看到 RESPONSE + NOTIFICATION）"
set +e
python3 "$CLIENT" --port "$PORT" --method 0x0001 --listen "$CLIENT_LISTEN"
CLIENT_RC=$?
set -e
if [[ $CLIENT_RC -ne 0 ]]; then
    echo "警告：someip_client.py 返回 $CLIENT_RC（没有收到匹配 RESPONSE？）" >&2
fi

echo "[4/5] 停止 demo 与 tcpdump"
kill -TERM "$GW_PID" 2>/dev/null || true
set +e
wait "$GW_PID" 2>/dev/null
GW_RC=$?
set -e
GW_PID=""
if [[ $GW_RC -ne 0 ]]; then
    echo "警告：demo 收到 SIGTERM 后返回 $GW_RC（预期 0；可能未处理 SIGTERM）" >&2
fi

kill -INT "$TCPDUMP_PID" 2>/dev/null || true
set +e
wait "$TCPDUMP_PID" 2>/dev/null
set -e
TCPDUMP_PID=""

if [[ ! -s "$OUT" ]]; then
    echo "没有产出 pcap：$OUT" >&2
    cat "$TCPDUMP_LOG" >&2 || true
    exit 1
fi

echo "[5/5] pcap 已产出：$OUT"
ls -lh "$OUT"

# ---- 可选的 tshark 自动校验（A44）----
if command -v tshark >/dev/null 2>&1; then
    if ! tshark -G protocols 2>/dev/null | grep -qi someip; then
        echo
        echo "tshark 可用，但没有 SOME/IP dissector；跳过自动断言。" >&2
        echo "  请在 Wireshark 安装/启用 SOME/IP 协议后重试，或手工打开 pcap。" >&2
        exit 0
    fi
    echo
    echo "tshark 校验（Decode As: tcp.port==$PORT → someip）："
    TS_OUT="$(tshark -r "$OUT" -d "tcp.port==$PORT,someip" -Y someip \
        -T fields -E separator='|' -e someip.messageid -e someip.message_type 2>/dev/null || true)"
    TS_COUNT="$(printf '%s\n' "$TS_OUT" | grep -c . || true)"
    if [[ "$TS_COUNT" -gt 0 ]]; then
        printf '%s\n' "$TS_OUT" | head -n 12 | sed 's/^/  /'
        MISSING=""
        printf '%s\n' "$TS_OUT" | grep -Eiq '12348001|1234[^0-9A-Fa-f]*8001' \
            || MISSING+=" messageid(0x12348001)"
        printf '%s\n' "$TS_OUT" | grep -Eiq '12348002|1234[^0-9A-Fa-f]*8002' \
            || MISSING+=" messageid(0x12348002)"
        has_type() {
            printf '%s\n' "$TS_OUT" | awk -F'|' -v re="$1" '{
                v=$2; gsub(/[ \t\r]/,"",v);
                if (v ~ re) { found=1 }
            } END { exit(found ? 0 : 1) }'
        }
        has_type '^(0x0?0|0)$' || MISSING+=" REQUEST(0x00)"
        has_type '^(0x80|128)$' || MISSING+=" RESPONSE(0x80)"
        has_type '^(0x0?2|2)$' || MISSING+=" NOTIFICATION(0x02)"
        if [[ -z "$MISSING" ]]; then
            echo "  [ OK ] pcap 中可解析出 SOME/IP 报文（$TS_COUNT 条），含 REQUEST/RESPONSE/NOTIFICATION 与 0x12348001/0x12348002"
        else
            echo "  [FAIL] tshark 解析到 $TS_COUNT 条 SOME/IP，但缺少：$MISSING" >&2
            echo "  观察到的 (messageid|message_type)：" >&2
            printf '%s\n' "$TS_OUT" | head -n 12 | sed 's/^/    /' >&2
            echo "  手工核对：tshark -r \"$OUT\" -d tcp.port==$PORT,someip -Y someip -V | head" >&2
            exit 1
        fi
    else
        echo "  [FAIL] tshark 没有解析出 any someip 字段（检查 dissector / 端口映射）" >&2
        echo "  手工验证：tshark -r \"$OUT\" -d tcp.port==$PORT,someip -Y someip -V | head" >&2
        exit 1
    fi
else
    echo
    echo "未检测到 tshark；请用 Wireshark 手工验证（A35）："
    echo "  1. 打开 $OUT"
    echo "  2. 首选项 → Protocols → SOME/IP：启用；或右键报文 → Decode As → SOME/IP（TCP 端口 $PORT）"
    echo "  3. 显示过滤器输入：someip"
    echo "  4. 预期看到：REQUEST / RESPONSE / NOTIFICATION（Message ID 0x1234:0x8001、0x1234:0x8002）"
    echo "  5. 前置检查：tshark -G protocols | grep -i someip（或 Wireshark 的 SOME/IP 设置）"
    echo "  6. 截图放 docs/，旁边附 payload 金标：EngineData 44 91 A0 00 C2 70 00 00 / VehicleStatus 42 3A 66 66 01"
    echo "  注意：M3.2.7 是静态订阅演示模式（无 SD），pcap 里没有 Offer/Subscribe 是预期。"
fi

echo
echo "完成：pcap = $OUT"
