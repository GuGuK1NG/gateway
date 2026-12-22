#!/usr/bin/env bash
# 建一个虚拟 CAN 接口，供开发和测试用。
#
#   ./scripts/setup_vcan.sh          # 建 vcan0
#   ./scripts/setup_vcan.sh vcan1    # 建指定名字
#
# vcan 是纯软件的 CAN 接口：同一个接口上的多个 socket 能互相收发，
# 但没有电气层、没有 ACK、没有错误帧、没有 bus-off。
# 所以它能验证 90% 的代码逻辑，验证不了总线异常处理。
set -euo pipefail

IFACE="${1:-vcan0}"

if [[ $EUID -ne 0 ]]; then
    echo "需要 root：sudo $0 $IFACE" >&2
    exit 1
fi

modprobe vcan

if ip link show "$IFACE" >/dev/null 2>&1; then
    echo "$IFACE 已存在"
else
    ip link add dev "$IFACE" type vcan
    echo "$IFACE 创建成功"
fi

ip link set up "$IFACE"
ip -br link show "$IFACE"

echo
echo "自测："
echo "  candump $IFACE &"
echo "  cansend $IFACE 123#DEADBEEF"
