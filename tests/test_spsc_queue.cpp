// SpscQueue 验收测试
//
// 现状：因为 spsc_queue.h 里是桩实现，这些测试应该是**红的**。
// 目标：把 try_push / try_pop / size 实现出来，让本文件全绿。
//
// 跑法：
//   cmake -B ../build/debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
//   cmake --build ../build/debug -j$(nproc)
//   ./build/debug/tests/test_spsc_queue
//   或者 ctest --test-dir ../build/debug --output-on-failure

#include "gateway/base/spsc_queue.h"

#include "check.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

using gateway::base::SpscQueue;

namespace {

// ---------------------------------------------------------------------------
// 1. 空队列：pop 必须失败，且不能改动 out
// ---------------------------------------------------------------------------
void test_pop_on_empty() {
    check::begin("pop_on_empty");

    SpscQueue<int, 8> q;
    int value = 42;
    CHECK_FALSE(q.try_pop(value));
    CHECK_EQ(value, 42);  // 失败时 out 不允许被改
    CHECK_EQ(q.size(), std::size_t{0});

    check::end("pop_on_empty");
}

// ---------------------------------------------------------------------------
// 2. FIFO 顺序
// ---------------------------------------------------------------------------
void test_fifo_order() {
    check::begin("fifo_order");

    SpscQueue<int, 8> q;
    CHECK_TRUE(q.try_push(10));
    CHECK_TRUE(q.try_push(20));
    CHECK_TRUE(q.try_push(30));
    CHECK_EQ(q.size(), std::size_t{3});

    int value = 0;
    CHECK_TRUE(q.try_pop(value));
    CHECK_EQ(value, 10);
    CHECK_TRUE(q.try_pop(value));
    CHECK_EQ(value, 20);
    CHECK_TRUE(q.try_pop(value));
    CHECK_EQ(value, 30);
    CHECK_FALSE(q.try_pop(value));

    check::end("fifo_order");
}

// ---------------------------------------------------------------------------
// 3. 容量边界：能放满 Capacity 个，第 Capacity+1 个必须失败
//    （很多教科书版本只能放 Capacity-1 个，这里不允许）
// ---------------------------------------------------------------------------
void test_capacity_boundary() { 
    constexpr std::size_t kCap = 8;
    check::begin("capacity_boundary");

    SpscQueue<int, kCap> q;
    for (std::size_t i = 0; i < kCap; ++i) {
        CHECK_TRUE(q.try_push(static_cast<int>(i)));
    }
    CHECK_EQ(q.size(), kCap);

    // 满了，必须拒绝，且不能覆盖已有的 0
    CHECK_FALSE(q.try_push(999));

    int value = -1;
    CHECK_TRUE(q.try_pop(value));
    CHECK_EQ(value, 0);  // 证明没被 999 覆盖

    // 腾出一个位置后应该能再进
    CHECK_TRUE(q.try_push(999));
    CHECK_EQ(q.size(), kCap);

    check::end("capacity_boundary");
}

// ---------------------------------------------------------------------------
// 4. 环绕：写满 → 读空 → 再写满，反复多轮（游标必须能绕回去）
// ---------------------------------------------------------------------------
void test_wraparound() {
    constexpr int kCap = 4;
    constexpr int kRounds = 10;
    check::begin("wraparound");

    SpscQueue<int, kCap> q;
    for (int round = 0; round < kRounds; ++round) {
        for (int i = 0; i < kCap; ++i) {
            CHECK_TRUE(q.try_push(round * 100 + i));
        }
        for (int i = 0; i < kCap; ++i) {
            int value = -1;
            CHECK_TRUE(q.try_pop(value));
            CHECK_EQ(value, round * 100 + i);
        }
    }

    check::end("wraparound");
}

// ---------------------------------------------------------------------------
// 5. 非平凡类型：std::string 超过 SSO 长度，验证构造/析构没写坏
// ---------------------------------------------------------------------------
void test_non_trivial_type() {
    check::begin("non_trivial_type");

    SpscQueue<std::string, 4> q;
    const std::string long_text(100, 'a');  // 100 字节，必然走堆
    CHECK_TRUE(q.try_push(long_text));

    std::string out;
    CHECK_TRUE(q.try_pop(out));
    CHECK_EQ(out.size(), std::size_t{100});
    CHECK_TRUE(out == long_text);

    check::end("non_trivial_type");
}

// ---------------------------------------------------------------------------
// 6. move-only 类型：std::unique_ptr 不能拷贝，只能移动
// ---------------------------------------------------------------------------
void test_move_only_type() {
    check::begin("move_only_type");

    SpscQueue<std::unique_ptr<int>, 4> q;
    CHECK_TRUE(q.try_push(std::make_unique<int>(7)));

    std::unique_ptr<int> out;
    CHECK_TRUE(q.try_pop(out));
    CHECK_TRUE(out != nullptr);
    // 注意：桩实现下 out 还是空指针，直接解引用会段错误。测试本身不能崩。
    if (out != nullptr) {
        CHECK_EQ(*out, 7);
    }

    check::end("move_only_type");
}

// ---------------------------------------------------------------------------
// 7. 并发：1 生产者 + 1 消费者
//    验证三件事：不丢、不乱序、不死锁。
//    带 10 秒超时，防止桩实现把测试挂死。
// ---------------------------------------------------------------------------
void test_concurrent_single_producer_consumer() {
    constexpr int kItems = 200000;
    check::begin("concurrent_single_producer_consumer");

    SpscQueue<int, 1024> q;
    std::atomic<bool> timed_out{false};
    std::atomic<int> received{0};
    std::atomic<int> first_bad{-1};

    std::thread producer([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int i = 0;
        while (i < kItems) {
            if (q.try_push(i)) {
                ++i;
            } else {
                if (std::chrono::steady_clock::now() > deadline) {
                    timed_out.store(true);
                    return;
                }
                std::this_thread::yield();
            }
        }
    });

    std::thread consumer([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        int expected = 0;
        while (expected < kItems) {
            int value = -1;
            if (q.try_pop(value)) {
                if (value != expected && first_bad.load() < 0) {
                    first_bad.store(expected);
                }
                ++expected;
                received.store(expected);
            } else {
                if (std::chrono::steady_clock::now() > deadline) {
                    timed_out.store(true);
                    return;
                }
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    CHECK_FALSE(timed_out.load());          // 没超时
    CHECK_EQ(first_bad.load(), -1);         // 没有乱序/丢元素
    CHECK_EQ(received.load(), kItems);      // 全部收到
    CHECK_EQ(q.size(), std::size_t{0});     // 收完应为空

    check::end("concurrent_single_producer_consumer");
}

// ---------------------------------------------------------------------------
// 8. 编译期约束（不写运行代码，编译不过就说明接口被改坏了）
// ---------------------------------------------------------------------------
static_assert(!std::is_copy_constructible_v<SpscQueue<int, 8>>, "队列不可拷贝");
static_assert(!std::is_copy_assignable_v<SpscQueue<int, 8>>, "队列不可拷贝赋值");
static_assert(SpscQueue<int, 8>::capacity() == 8, "capacity() 必须等于模板参数");

}  // namespace

int main() {
    test_pop_on_empty();
    test_fifo_order();
    test_capacity_boundary();
    test_wraparound();
    test_non_trivial_type();
    test_move_only_type();
    test_concurrent_single_producer_consumer();

    return check::summary();
}
