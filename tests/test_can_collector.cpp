// CanCollector 验收测试（跑在 vcan0 上）
//
// 前提：
//   sudo ./scripts/setup_vcan.sh
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_can_collector

#include "gateway/can/can_collector.h"
#include "gateway/can/frame_sink.h"
#include "gateway/can/socketcan.h"

#include "check.h"

#include <net/if.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

using gateway::base::SpscQueue;
using gateway::can::CanCollector;
using gateway::can::CanFrame;
using gateway::can::FrameSink;
using gateway::can::SocketCan;
using gateway::can::SpscQueueSink;

namespace {

constexpr const char *kIface = "vcan0";

bool iface_exists() {
    return if_nametoindex(kIface) != 0;
}

/// 只是数数，不存帧
class CountingSink final : public FrameSink {
public:
    bool push(const CanFrame &frame) override {
        last_id.store(frame.id, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_release);
        return accept.load(std::memory_order_acquire);
    }

    std::atomic<int> count{0};
    std::atomic<std::uint32_t> last_id{0};
    std::atomic<bool> accept{true};
};

/// 永远拒收，用来验证背压路径
class RejectingSink final : public FrameSink {
public:
    bool push(const CanFrame &) override {
        attempts.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::atomic<int> attempts{0};
};

bool wait_count(const std::atomic<int> &counter, int target, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

CanFrame make_frame(std::uint32_t id, std::uint8_t dlc = 4) {
    CanFrame f;
    f.id = id;
    f.dlc = dlc;
    for (std::uint8_t i = 0; i < dlc; ++i) {
        f.data[i] = static_cast<std::uint8_t>(i);
    }
    return f;
}

// ---------------------------------------------------------------------------
// 1. 启动 / 停止 / 幂等
// ---------------------------------------------------------------------------
void test_start_stop() {
    check::begin("start_stop");

    SocketCan can(kIface);
    CHECK_TRUE(can.is_open());
    CountingSink sink;

    CanCollector collector(can, sink);
    CHECK_FALSE(collector.running());
    CHECK_TRUE(collector.start());
    CHECK_TRUE(collector.running());

    collector.stop();
    CHECK_FALSE(collector.running());

    collector.stop();               // 幂等
    CHECK_FALSE(collector.running());
    CHECK_FALSE(collector.start()); // 停掉之后不再允许重启
    CHECK_FALSE(collector.running()); // start() 失败时不能把内部状态改成"正在运行"

    check::end("start_stop");
}

// ---------------------------------------------------------------------------
// 2. 真的能把帧搬过来
// ---------------------------------------------------------------------------
void test_collects_frames() {
    check::begin("collects_frames");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(rx.is_open());
    CHECK_TRUE(tx.is_open());
    CHECK_TRUE(tx.set_recv_own(false));

    CountingSink sink;
    CanCollector collector(rx, sink);
    CHECK_TRUE(collector.start());

    constexpr int kFrames = 20;
    for (int i = 0; i < kFrames; ++i) {
        CHECK_TRUE(tx.send(make_frame(0x400 + static_cast<std::uint32_t>(i))));
    }

    CHECK_TRUE(wait_count(sink.count, kFrames));
    CHECK_EQ(sink.count.load(), kFrames);
    CHECK_EQ(sink.last_id.load(), 0x400u + kFrames - 1);

    collector.stop();

    const auto stats = collector.stats();
    CHECK_EQ(stats.rx_frames, static_cast<std::uint64_t>(kFrames));
    CHECK_EQ(stats.delivered, static_cast<std::uint64_t>(kFrames));
    CHECK_EQ(stats.dropped, std::uint64_t{0});
    CHECK_TRUE(stats.wakeups > 0);

    check::end("collects_frames");
}

// ---------------------------------------------------------------------------
// 3. 背压：sink 拒收时不阻塞、不重试，只计数
// ---------------------------------------------------------------------------
void test_sink_full_drops() {
    check::begin("sink_full_drops");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(tx.set_recv_own(false));

    RejectingSink sink;
    CanCollector collector(rx, sink);
    CHECK_TRUE(collector.start());

    constexpr int kFrames = 10;
    for (int i = 0; i < kFrames; ++i) {
        CHECK_TRUE(tx.send(make_frame(0x500 + static_cast<std::uint32_t>(i))));
    }

    // 线程必须还活着（没被拒收拖死）
    CHECK_TRUE(wait_count(sink.attempts, kFrames, 2000));
    CHECK_TRUE(collector.running());

    collector.stop();

    const auto stats = collector.stats();
    CHECK_EQ(stats.dropped, static_cast<std::uint64_t>(kFrames));
    CHECK_EQ(stats.delivered, std::uint64_t{0}); // 一帧都没交出去

    check::end("sink_full_drops");
}

// ---------------------------------------------------------------------------
// 4. stop() 的延迟必须受控（epoll 超时决定）
// ---------------------------------------------------------------------------
void test_stop_latency() {
    check::begin("stop_latency");

    SocketCan rx(kIface);
    CountingSink sink;
    CanCollector collector(rx, sink);
    CHECK_TRUE(collector.start());

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    const auto t0 = std::chrono::steady_clock::now();
    collector.stop();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();

    CHECK_TRUE(elapsed < 500); // 默认超时 50ms，留足余量
    check::end("stop_latency");
}

// ---------------------------------------------------------------------------
// 5. 端到端：SpscQueueSink + 消费端拉取
// ---------------------------------------------------------------------------
void test_end_to_end_with_queue() {
    check::begin("end_to_end_with_queue");

    SocketCan rx(kIface);
    SocketCan tx(kIface);
    CHECK_TRUE(tx.set_recv_own(false));

    SpscQueue<CanFrame, 256> queue;
    SpscQueueSink<256> sink(queue);
    CanCollector collector(rx, sink);
    CHECK_TRUE(collector.start());

    constexpr std::uint32_t kFrames = 32;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        CHECK_TRUE(tx.send(make_frame(0x600 + i, 8)));
    }

    // 消费端：从队列里拉
    std::uint32_t received = 0;
    std::uint32_t expected_id = 0x600;
    bool order_ok = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (received < kFrames && std::chrono::steady_clock::now() < deadline) {
        CanFrame frame;
        if (queue.try_pop(frame)) {
            if (frame.id != expected_id) {
                order_ok = false;
            }
            ++expected_id;
            ++received;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    CHECK_EQ(received, kFrames);
    CHECK_TRUE(order_ok);

    collector.stop();
    check::end("end_to_end_with_queue");
}

} // namespace

int main(int argc, char** argv) {
    check::g_filter = (argc > 1) ? argv[1] : nullptr;

    if (!iface_exists()) {
        std::printf("[SKIP] 找不到 %s\n", kIface);
        std::printf("       先执行： sudo ./scripts/setup_vcan.sh\n");
        return 0;
    }

    if (check::selected("start_stop")) {
        test_start_stop();
    }
    if (check::selected("collects_frames")) {
        test_collects_frames();
    }
    if (check::selected("sink_full_drops")) {
        test_sink_full_drops();
    }
    if (check::selected("stop_latency")) {
        test_stop_latency();
    }
    if (check::selected("end_to_end_with_queue")) {
        test_end_to_end_with_queue();
    }

    return check::summary();
}