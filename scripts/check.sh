#!/usr/bin/env bash
# 机械检查：客观项，不依赖"谁记得"。
#
# 用法：
#   ./scripts/check.sh          # 完整检查
#   ./scripts/check.sh --fast   # 只查文档一致性，跳过构建与测试
#
# 退出码：0 全部通过；1 有失败项。
#
# 注意：脚本从仓库根（gateway/ 的父目录）运行，路径统一带 gateway/ 前缀。

set -uo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 1

FAST=0
[ "${1:-}" = "--fast" ] && FAST=1

FAIL=0
ok()   { printf '  [ OK ] %s\n' "$1"; }
bad()  { printf '  [FAIL] %s\n' "$1"; FAIL=1; }
warn() { printf '  [WARN] %s\n' "$1"; }

echo "=============================================="
echo " 机械检查（根目录：$ROOT）"
echo "=============================================="

# ---------------------------------------------------------------------------
echo
echo "[1] 违规构建目录"
# ---------------------------------------------------------------------------
if [ -d gateway/build ] && [ -n "$(ls -A gateway/build 2>/dev/null)" ]; then
    bad "gateway/build/ 非空——构建目录必须在 VM 本地（~/build/*），不能放共享目录"
else
    ok "无违规构建目录"
fi

# ---------------------------------------------------------------------------
echo
echo "[2] 门面表述"
# ---------------------------------------------------------------------------
STALE=$(grep -rn "测试是红的\|接口就绪，实现待填\|恒返回 false\|TODO 桩" \
        gateway/include gateway/src gateway/README.md 2>/dev/null | head -n 5)
if [ -n "$STALE" ]; then
    bad "残留过时表述（会让人以为项目没跑通）："
    echo "$STALE" | sed 's/^/        /'
else
    ok "无过时表述"
fi

# ---------------------------------------------------------------------------
echo
echo "[3] 文档 M3.2.x 编号"
# ---------------------------------------------------------------------------
INVALID=$(grep -rhoE "M3\.2\.[0-9]+" ./*.md gateway/*.md 2>/dev/null \
          | sort -u | grep -vE "M3\.2\.(1|2|3|4|5|6|7|8|9)$")
if [ -n "$INVALID" ]; then
    bad "出现未定义编号（应为 3.2.1–3.2.9）：$INVALID"
else
    ok "编号在 3.2.1–3.2.9 范围内"
fi

# ---------------------------------------------------------------------------
echo
echo "[4] 架构红线：someip/ 不得依赖 net/ 或 can/"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "gateway/net/\|gateway/can/" \
       gateway/include/gateway/someip gateway/src/someip 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "someip 反向依赖 net/can（见 ARCHITECTURE.md §1）："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "someip 未依赖 net/can"
fi

# ---------------------------------------------------------------------------
echo
echo "[5] 架构红线：core/ 不得依赖 net/"
# ---------------------------------------------------------------------------
if [ -d gateway/include/gateway/core ] || [ -d gateway/src/core ]; then
    VIOL=$(grep -rn "gateway/net/" gateway/include/gateway/core gateway/src/core 2>/dev/null | head -n 5)
    if [ -n "$VIOL" ]; then
        bad "core 依赖 net/（core 只产出 Outbound，由 app 路由）："
        echo "$VIOL" | sed 's/^/        /'
    else
        ok "core 未依赖 net/"
    fi
else
    warn "core/ 尚未创建，跳过"
fi

# ---------------------------------------------------------------------------
echo
echo "[6] someip 不得链接线程库"
# ---------------------------------------------------------------------------
if grep -q "gateway_someip" gateway/CMakeLists.txt 2>/dev/null; then
    LINKLINE=$(grep "target_link_libraries(gateway_someip" gateway/CMakeLists.txt)
    if echo "$LINKLINE" | grep -q "Threads"; then
        bad "gateway_someip 链接了 Threads——纯逻辑层不应依赖线程"
    else
        ok "gateway_someip 未链接 Threads"
    fi
else
    warn "CMakeLists 里没有 gateway_someip，跳过"
fi

# ---------------------------------------------------------------------------
echo
echo "[7] someip 实现里不得出现 socket/线程头"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "sys/socket.h\|arpa/inet.h\|<thread>\|<mutex>\|pthread" \
       gateway/include/gateway/someip gateway/src/someip 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "someip 层出现了传输/线程相关头文件："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "someip 层是纯逻辑"
fi

# ---------------------------------------------------------------------------
echo
echo "[8] 构建与测试"
# ---------------------------------------------------------------------------
if [ "$FAST" -eq 0 ]; then
    BUILD_DIR="${BUILD_DIR:-$HOME/build/debug}"
    if [ -d "$BUILD_DIR" ]; then
        if cmake --build "$BUILD_DIR" -j4 >/tmp/gw_check_build.log 2>&1; then
            ok "构建通过"
        else
            bad "构建失败，见 /tmp/gw_check_build.log"
        fi
        CTEST_OUT=$(ctest --test-dir "$BUILD_DIR" 2>&1)
        SUMMARY=$(echo "$CTEST_OUT" | grep "tests passed" | tail -n1)
        if echo "$SUMMARY" | grep -q "100% tests passed"; then
            ok "ctest 全绿：$SUMMARY"
        else
            bad "ctest 未全绿：${SUMMARY:-无输出}"
        fi
    else
        warn "找不到 $BUILD_DIR，先跑 cmake -B"
    fi
else
    warn "--fast 模式，跳过构建与测试"
fi

# ---------------------------------------------------------------------------
echo
echo "=============================================="
if [ "$FAIL" -ne 0 ]; then
    echo " 检查未通过"
    exit 1
fi
echo " 全部通过"