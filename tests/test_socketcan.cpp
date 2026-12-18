// SocketCan 验收测试（跑在 vcan0 上）
//
// 前提：先建虚拟接口
//   sudo ./scripts/setup_vcan.sh
// 没建的话本文件会打印提示并跳过（返回 0）。
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_socketcan

#include "gateway/can/socketcan.h"

#include "check.h"

#include <net/if.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

using gateway::can::CanFrame;
using gateway::can::SocketCan;

namespace {

constexpr const char *kIface = "vcan0";

bool iface_exists() {
    return if_nametoindex(kIface) != 0;
}

/// 等指定数量的帧到齐；超时返回已收到的数量
std::size_t wait_frames(SocketCan &rx, CanFrame *out, std::size_t expected, int timeout_ms = 500) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::size_t total = 0;
    while (total < expected) {
        const std::size_t got = rx.receive(out + total, expected - total);
        if (got > 0) {
            total += got;
            continue;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return total;
}

/// 收一小段时间内的所有帧（用于验证「不该收到的没收到」）
std::size_t collect_for(SocketCan &rx, CanFrame *out, std::size_t max, int quiet_ms = 100) {
    std::size_t total = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(quiet_ms);
    while (total < max) {
        const std::size_t got = rx.receive(out + total, max - total);
        if (got > 0) {
            total += got;
            continue;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return total;
}

CanFrame make_frame(std::uint32_t id, std::uint8_t dlc) {
    CanFrame f;
    f.id = id;
    f.dlc = dlc;
    for (std::uint8_t i = 0; i < dlc; ++i) {
        f.data[i] = static_cast<std::uint8_t>(0xA0 + i);
    }
    return f;
}

// ---------------------------------------------------------------------------
// 1. 打开接口
// ---------------------------------------------------------------------------
void test_open() {
    check::begin("open");

    SocketCan can(kIface);
    CHECK_TRUE(can.is_open());
    CHECK_TRUE(can.fd() >= 0);
    CHECK_TRUE(can.ifindex() != 0);

    check::end("open");
}

// ---------------------------------------------------------------------------
// 2. 打开不存在的接口必须失败，而且不能崩
// ---------------------------------------------------------------------------
void test_open_nonexistent() {
    check::begin("open_nonexistent");

    SocketCan can("can_not_exist_0");
    CHECK_FALSE(can.is_open());
    CHECK_TRUE(!can.reason().empty());

    check::end("open_nonexistent");
}

// ---------------------------------------------------------------------------
// 3. 发一帧、收一帧
// ---------------------------------------------------------------------------
void test_send_receive() {
    check::begin("send_receive");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(rx.is_open());
    CHECK_TRUE(tx.is_open());
    CHECK_TRUE(tx.set_recv_own(false)); // 发送方自己不收自己的帧（默认就是关的，显式写出来） // 不然发送方自己也会收到

    const CanFrame frame = make_frame(0x123, 4);
    CHECK_TRUE(tx.send(frame));

    CanFrame out[8];
    const std::size_t n = wait_frames(rx, out, 1);
    CHECK_EQ(n, std::size_t{1});
    CHECK_EQ(out[0].id, 0x123u);
    CHECK_EQ(static_cast<unsigned>(out[0].dlc), 4u);
    CHECK_EQ(static_cast<unsigned>(out[0].data[0]), 0xA0u);
    CHECK_EQ(static_cast<unsigned>(out[0].data[3]), 0xA3u);
    CHECK_FALSE(out[0].extended);

    check::end("send_receive");
}

// ---------------------------------------------------------------------------
// 4. 硬件过滤：只收订阅的 ID
// ---------------------------------------------------------------------------
void test_filter() {
    check::begin("filter");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(rx.set_filters({0x100}));
    CHECK_TRUE(tx.set_recv_own(false)); // 发送方自己不收自己的帧（默认就是关的，显式写出来）

    CHECK_TRUE(tx.send(make_frame(0x100, 2)));
    CHECK_TRUE(tx.send(make_frame(0x200, 2)));

    CanFrame out[8];
    const std::size_t n = collect_for(rx, out, 8);
    CHECK_EQ(n, std::size_t{1}); // 0x200 必须被过滤掉
    CHECK_EQ(out[0].id, 0x100u);

    check::end("filter");
}

// ---------------------------------------------------------------------------
// 5. 批量收：50 帧，一次最多取 8，顺序不能乱
// ---------------------------------------------------------------------------
void test_batch_receive() {
    check::begin("batch_receive");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(tx.set_recv_own(false)); // 发送方自己不收自己的帧（默认就是关的，显式写出来）

    constexpr std::uint32_t kCount = 50;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        CHECK_TRUE(tx.send(make_frame(0x300 + i, 2)));
    }

    CanFrame out[8];
    std::uint32_t total = 0;
    bool order_ok = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (total < kCount) {
        const std::size_t n = rx.receive(out, 8);
        for (std::size_t i = 0; i < n; ++i) {
            if (out[i].id != 0x300 + total) {
                order_ok = false;
            }
            ++total;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            break;
        }
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    CHECK_EQ(static_cast<unsigned>(total), kCount);
    CHECK_TRUE(order_ok);

    check::end("batch_receive");
}

// ---------------------------------------------------------------------------
// 6. 29 位扩展 ID + DLC 边界
// ---------------------------------------------------------------------------
void test_extended_and_dlc() {
    check::begin("extended_and_dlc");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(tx.set_recv_own(false)); // 发送方自己不收自己的帧（默认就是关的，显式写出来）

    CanFrame ext;
    ext.id = 0x1ABCDEF;
    ext.extended = true;
    ext.dlc = 8;
    for (std::uint8_t i = 0; i < 8; ++i) {
        ext.data[i] = i;
    }
    CHECK_TRUE(tx.send(ext));

    CanFrame empty;
    empty.id = 0x7FF; // 标准帧最大 ID
    empty.dlc = 0;
    CHECK_TRUE(tx.send(empty));

    CanFrame out[4];
    const std::size_t n = wait_frames(rx, out, 2);
    CHECK_EQ(n, std::size_t{2});
    CHECK_TRUE(out[0].extended);
    CHECK_EQ(out[0].id, 0x1ABCDEFu);
    CHECK_EQ(static_cast<unsigned>(out[0].dlc), 8u);
    CHECK_EQ(static_cast<unsigned>(out[0].data[7]), 7u);
    CHECK_FALSE(out[1].extended);
    CHECK_EQ(out[1].id, 0x7FFu);
    CHECK_EQ(static_cast<unsigned>(out[1].dlc), 0u);

    check::end("extended_and_dlc");
}

// ---------------------------------------------------------------------------
// 7. 统计计数
// ---------------------------------------------------------------------------
void test_stats() {
    check::begin("stats");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(tx.set_recv_own(false)); // 发送方自己不收自己的帧（默认就是关的，显式写出来）

    for (int i = 0; i < 5; ++i) {
        CHECK_TRUE(tx.send(make_frame(0x10, 1)));
    }
    CanFrame out[8];
    CHECK_EQ(wait_frames(rx, out, 5), std::size_t{5});

    CHECK_EQ(tx.stats().tx_frames, std::uint64_t{5});
    CHECK_EQ(rx.stats().rx_frames, std::uint64_t{5});

    check::end("stats");
}

} // namespace

int main() {
    if (!iface_exists()) {
        std::printf("[SKIP] 找不到 %s\n", kIface);
        std::printf("       先执行： sudo ./scripts/setup_vcan.sh\n");
        return 0;
    }

    test_open();
    test_open_nonexistent();
    test_send_receive();
    test_filter();
    test_batch_receive();
    test_extended_and_dlc();
    test_stats();

    return check::summary();
}
