#!/usr/bin/env bash
# 机械检查：客观项，不依赖"谁记得"。
#
# 用法：
#   ./scripts/check.sh          # 完整检查
#   ./scripts/check.sh --fast   # 只查文档一致性，跳过构建与测试
#
# 退出码：0 全部通过；1 有失败项。
#
# 脚本位置：<repo>/scripts/check.sh；cd 到 git 仓库根（= 脚本的上一级目录）。
# 2026-12-20 改进：仓库根改为脚本上级；新增 sd 依赖红线、docs 入仓检查、README check 数对比。

set -uo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO" || exit 1

FAST=0
[ "${1:-}" = "--fast" ] && FAST=1

FAIL=0
ok()   { printf '  [ OK ] %s\n' "$1"; }
bad()  { printf '  [FAIL] %s\n' "$1"; FAIL=1; }
warn() { printf '  [WARN] %s\n' "$1"; }

echo "=============================================="
echo " 机械检查（仓库根：$REPO）"
echo "=============================================="

# ---------------------------------------------------------------------------
echo
echo "[1] 违规构建目录（必须建在 VM 本地 ~/build/*）"
# ---------------------------------------------------------------------------
if [ -d build ] && [ -n "$(ls -A build 2>/dev/null)" ]; then
    bad "仓库里的 build/ 非空——构建目录必须放 VM 本地（~/build/*）"
else
    ok "无违规构建目录"
fi

# ---------------------------------------------------------------------------
echo
echo "[2] 门面表述（不得残留"待实现/测试是红的"）"
# ---------------------------------------------------------------------------
STALE=$(grep -rn "测试是红的\|接口就绪，实现待填\|TODO 桩\|待实现\|你要实现\|你的验收标准\|当前任务：" \
        include src README.md ARCHITECTURE.md 2>/dev/null | head -n 5)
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
INVALID=$(grep -rhoE "M3\.2\.[0-9]+" docs/*.md README.md ARCHITECTURE.md 2>/dev/null \
          | sort -u | grep -vE "M3\.2\.(1|2|3|4|5|6|7|8|9)$" || true)
if [ -n "$INVALID" ]; then
    bad "出现未定义编号（应为 3.2.1–3.2.9）：$INVALID"
else
    ok "编号在 3.2.1–3.2.9 范围内"
fi

# ---------------------------------------------------------------------------
echo
echo "[4] 架构红线：someip/ 不得依赖 net/ 或 can/"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "gateway/net/\|gateway/can/" include/gateway/someip src/someip 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "someip 反向依赖 net/can（见 ARCHITECTURE.md §1）："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "someip 未依赖 net/can"
fi

# ---------------------------------------------------------------------------
echo
echo "[5] 架构红线：sd 不得依赖 event/service/net/can"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "gateway/someip/event.h\|gateway/someip/service.h\|gateway/net/\|gateway/can/" \
       include/gateway/someip/sd.h src/someip/sd.cpp 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "sd 依赖了业务层/传输层（sd 是字节层）："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "sd 是纯字节层（只依赖 message.h）"
fi

# ---------------------------------------------------------------------------
echo
echo "[6] 架构红线：core/ 不得依赖 net/"
# ---------------------------------------------------------------------------
if [ -d include/gateway/core ] || [ -d src/core ]; then
    VIOL=$(grep -rn "gateway/net/" include/gateway/core src/core 2>/dev/null | head -n 5)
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
echo "[7] someip 不得链接线程库"
# ---------------------------------------------------------------------------
LINKLINE=$(grep "target_link_libraries(gateway_someip" CMakeLists.txt 2>/dev/null || true)
if echo "$LINKLINE" | grep -q "Threads"; then
    bad "gateway_someip 链接了 Threads——纯逻辑层不应依赖线程"
else
    ok "gateway_someip 未链接 Threads"
fi

# ---------------------------------------------------------------------------
echo
echo "[8] someip 实现里不得出现 socket/线程/原子头"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "sys/socket.h\|arpa/inet.h\|<thread>\|<mutex>\|pthread\|<atomic>" \
       include/gateway/someip src/someip 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "someip 层出现了传输/线程/原子相关头文件："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "someip 层是纯逻辑（单线程、无原子）"
fi

# ---------------------------------------------------------------------------
echo
echo "[8b] core 实现里不得出现 socket/线程/原子头（core 是单线程纯逻辑）"
# ---------------------------------------------------------------------------
VIOL=$(grep -rn "sys/socket.h\|arpa/inet.h\|<thread>\|<mutex>\|pthread\|<atomic>" \
       include/gateway/core src/core 2>/dev/null | head -n 5)
if [ -n "$VIOL" ]; then
    bad "core 层出现了传输/线程/原子相关头文件："
    echo "$VIOL" | sed 's/^/        /'
else
    ok "core 层是单线程纯逻辑（无 socket/线程/原子头）"
fi

# ---------------------------------------------------------------------------
echo
echo "[9] 设计文档必须在仓库内且被 git 跟踪"
# ---------------------------------------------------------------------------
OUTSIDE=$(find .. -maxdepth 1 -name '*.md' 2>/dev/null | head -n 5)
if [ -n "$OUTSIDE" ]; then
    bad "工作区根目录还有未入仓的 md（请移入 docs/）："
    echo "$OUTSIDE" | sed 's/^/        /'
else
    ok "仓库外无散落的 md 文档"
fi

if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    UNTRACKED=$(git ls-files --others --exclude-standard docs 2>/dev/null | head -n 5)
    if [ -n "$UNTRACKED" ]; then
        bad "docs/ 下有未入 git 的文件："
        echo "$UNTRACKED" | sed 's/^/        /'
    else
        ok "docs/ 下无未跟踪文件"
    fi
    for need in "M3.2.6_协议层返工讨论.md" "M3.2.7_core与TCP整合讨论.md"; do
        if git ls-files --error-unmatch "docs/$need" >/dev/null 2>&1; then
            ok "已入仓：docs/$need"
        else
            bad "未入仓：docs/$need"
        fi
    done
else
    warn "不是 git 仓库，跳过 docs 入仓检查"
fi

# ---------------------------------------------------------------------------
echo
echo "[10] README check 数与实际一致"
# ---------------------------------------------------------------------------
if [ "$FAST" -eq 0 ]; then
    # 先构建，避免拿旧二进制核对 check 数
    BUILD_DIR="${BUILD_DIR:-$HOME/build/debug}"
    cmake --build "$BUILD_DIR" -j4 >/tmp/gw_check_build.log 2>&1 || true
    BUILD_DIR="$BUILD_DIR" python3 - <<'PY'
import os, re, subprocess, sys

build = os.environ.get("BUILD_DIR", os.path.expanduser("~/build/debug"))
readme = open("README.md", encoding="utf-8").read()

# (README 行里的关键词, 测试二进制)
mapping = [
    ("M1.1 SpscQueue", "test_spsc_queue"),
    ("M1.1 MPMC 队列", "test_mpmc_queue"),
    ("M1.2 线程池", "test_thread_pool"),
    ("M2.1 SocketCan", "test_socketcan"),
    ("M2.2 采集管线", "test_can_collector"),
    ("M2.3 DBC 解析", "test_dbc"),
    ("M3.1 TCP 网络层", "test_tcp_server"),
    ("M3.2.1 报文编解码", "test_someip_message"),
    ("M3.2.2 服务端方法分发", "test_someip_service"),
    ("M3.2.3 客户端请求管理", "test_someip_client"),
    ("M3.2.4 事件订阅与发布", "test_someip_event"),
    ("M3.2.5 SOME/IP 流式分帧", "test_someip_framer"),
    ("M3.2.6b SOME/IP-SD 解析", "test_someip_sd"),
    ("M3.2.7b core", "test_gateway_core"),
    ("M3.2.8 net/udp_server", "test_udp_server"),
]

bad = 0
for keyword, binary in mapping:
    line = next((l for l in readme.splitlines() if keyword in l and "checks" in l), None)
    if line is None:
        print(f"  [FAIL] README 找不到 {keyword} 的 check 数")
        bad = 1
        continue
    m = re.search(r"（(\d+)\s*checks", line)
    if not m:
        print(f"  [FAIL] README 的 {keyword} 行没有（N checks）格式")
        bad = 1
        continue
    claimed = int(m.group(1))

    path = os.path.join(build, "tests", binary)
    if not os.path.exists(path):
        print(f"  [FAIL] 找不到测试二进制 {path}")
        bad = 1
        continue
    out = subprocess.run([path], capture_output=True, text=True).stdout
    if "[SKIP]" in out:
        print(f"  [WARN] {binary} 被跳过（缺 vcan？），无法核对 {claimed} checks")
        continue
    am = re.search(r"checks:\s*(\d+)\s+failures:\s*(\d+)", out)
    if not am:
        print(f"  [FAIL] {binary} 输出里没有 checks/failures")
        bad = 1
        continue
    actual, failures = int(am.group(1)), int(am.group(2))
    if failures != 0:
        print(f"  [FAIL] {binary} 有 {failures} 个失败（{actual} checks）")
        bad = 1
    elif actual != claimed:
        print(f"  [FAIL] {binary} 实际 {actual} checks，README 写 {claimed}")
        bad = 1
    else:
        print(f"  [ OK ] {binary} = {actual} checks（与 README 一致）")
sys.exit(1 if bad else 0)
PY
    if [ $? -eq 0 ]; then
        ok "README check 数与实际一致"
    else
        bad "README check 数与实际不一致（见上）"
    fi
else
    warn "--fast 模式，跳过"
fi

# ---------------------------------------------------------------------------
echo
echo "[11] 构建与测试"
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
echo "[12] 7c 脚本静态检查（不依赖 vcan / 不跑 E2E）"
# ---------------------------------------------------------------------------
PYCACHE="/tmp/gw_check_pycache_$$"
if PYTHONPYCACHEPREFIX="$PYCACHE" python3 -m py_compile \
        scripts/someip_client.py scripts/test_someip_e2e.py >/tmp/gw_check_pyc.log 2>&1; then
    ok "python 脚本语法通过（someip_client / test_someip_e2e）"
else
    bad "python 脚本语法错误，见 /tmp/gw_check_pyc.log"
fi
rm -rf "$PYCACHE"
if bash -n scripts/capture_someip.sh scripts/setup_vcan.sh scripts/check.sh >/tmp/gw_check_sh.log 2>&1; then
    ok "bash 脚本语法通过（capture_someip / setup_vcan / check）"
else
    bad "bash 脚本语法错误，见 /tmp/gw_check_sh.log"
fi

# ---------------------------------------------------------------------------
echo
echo "=============================================="
if [ "$FAIL" -ne 0 ]; then
    echo " 检查未通过"
    exit 1
fi
echo " 全部通过"