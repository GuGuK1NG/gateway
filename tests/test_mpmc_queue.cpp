// MpmcQueue 验收测试
//
// 现状：mpmc_queue.h 里是桩，这些用例应该是红的。
// 目标：实现 try_push / try_pop / size，让本文件全绿。
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_mpmc_queue
//   ctest --test-dir ~/build/debug --output-on-failure

#include "gateway/base/mpmc_queue.h"

#include "check.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using gateway::base::MpmcQueue;

namespace {

// ---------------------------------------------------------------------------
// 1. 空队列：pop 失败且不改 out
// ---------------------------------------------------------------------------
void test_pop_on_empty() {
    check::begin("pop_on_empty");

    MpmcQueue<int, 8> q;
    int value = 42;
    CHECK_FALSE(q.try_pop(value));
    CHECK_EQ(value, 42);
    CHECK_EQ(q.size(), std::size_t{0});

    check::end("pop_on_empty");
}

// ---------------------------------------------------------------------------
// 2. 单线程 FIFO
// ---------------------------------------------------------------------------
void test_fifo_order() {
    check::begin("fifo_order");

    MpmcQueue<int, 8> q;
    CHECK_TRUE(q.try_push(10));
    CHECK_TRUE(q.try_push(20));
    CHECK_TRUE(q.try_push(30));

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
// 3. 容量边界：能放满 Capacity 个
// ---------------------------------------------------------------------------
void test_capacity_boundary() {
    constexpr std::size_t kCap = 8;
    check::begin("capacity_boundary");

    MpmcQueue<int, kCap> q;
    for (std::size_t i = 0; i < kCap; ++i) {
        CHECK_TRUE(q.try_push(static_cast<int>(i)));
    }
    CHECK_FALSE(q.try_push(999)); // 满了

    int value = -1;
    CHECK_TRUE(q.try_pop(value));
    CHECK_EQ(value, 0); // 没被 999 覆盖

    CHECK_TRUE(q.try_push(999));
    check::end("capacity_boundary");
}

// ---------------------------------------------------------------------------
// 4. 环绕多轮
// ---------------------------------------------------------------------------
void test_wraparound() {
    constexpr int kCap = 4;
    check::begin("wraparound");

    MpmcQueue<int, kCap> q;
    for (int round = 0; round < 10; ++round) {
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
// 5. 非平凡类型 / move-only
// ---------------------------------------------------------------------------
void test_non_trivial_type() {
    check::begin("non_trivial_type");

    MpmcQueue<std::string, 4> q;
    const std::string long_text(100, 'a');
    CHECK_TRUE(q.try_push(long_text));

    std::string out;
    CHECK_TRUE(q.try_pop(out));
    CHECK_EQ(out.size(), std::size_t{100});
    CHECK_TRUE(out == long_text);

    MpmcQueue<std::unique_ptr<int>, 4> q2;
    CHECK_TRUE(q2.try_push(std::make_unique<int>(7)));
    std::unique_ptr<int> p;
    CHECK_TRUE(q2.try_pop(p));
    CHECK_TRUE(p != nullptr);
    if (p != nullptr) {
        CHECK_EQ(*p, 7);
    }

    check::end("non_trivial_type");
}

// ---------------------------------------------------------------------------
// 6. 多生产者 + 多消费者：不丢、不重
//
//    每个生产者推 kPerProducer 个唯一值（value = pid * kPerProducer + i），
//    消费者统计每个值出现了几次，最后必须恰好 1 次。
//    这是 MPMC 最核心的正确性要求——CAS 抢位置抢错了，这里立刻暴露。
// ---------------------------------------------------------------------------
void test_multi_producer_multi_consumer() {
    constexpr int kProducers = 4;
    constexpr int kConsumers = 4;
    constexpr int kPerProducer = 50000;
    constexpr std::size_t kCap = 1024;
    constexpr std::size_t kTotal = static_cast<std::size_t>(kProducers) * kPerProducer;

    check::begin("multi_producer_multi_consumer");

    MpmcQueue<int, kCap> queue;

    // 每个值的出现次数，最后必须全是 1
    std::vector<std::atomic<int>> hits(kTotal);
    for (auto& hit : hits) {
        hit.store(0, std::memory_order_relaxed);
    }

    std::atomic<bool> timed_out{false};
    std::atomic<int> producers_done{0};
    std::atomic<std::size_t> popped{0};

    std::vector<std::thread> threads;
    threads.reserve(kProducers + kConsumers);

    for (int p = 0; p < kProducers; ++p) {
        threads.emplace_back([&queue, p, &timed_out, &producers_done] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            for (int i = 0; i < kPerProducer; ++i) {
                const int value = p * kPerProducer + i;
                while (!queue.try_push(value)) {
                    if (std::chrono::steady_clock::now() > deadline) {
                        timed_out.store(true);
                        producers_done.fetch_add(1);
                        return;
                    }
                    std::this_thread::yield();
                }
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    for (int c = 0; c < kConsumers; ++c) {
        threads.emplace_back([&queue, &hits, &timed_out, &producers_done, &popped] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            for (;;) {
                int value = 0;
                if (queue.try_pop(value)) {
                    if (value >= 0 && static_cast<std::size_t>(value) < kTotal) {
                        hits[static_cast<std::size_t>(value)].fetch_add(1, std::memory_order_relaxed);
                    }
                    popped.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                // 队列空了：如果生产者都收工了，把剩下的排空后退出
                if (producers_done.load(std::memory_order_acquire) == kProducers) {
                    while (queue.try_pop(value)) {
                        if (value >= 0 && static_cast<std::size_t>(value) < kTotal) {
                            hits[static_cast<std::size_t>(value)].fetch_add(1, std::memory_order_relaxed);
                        }
                        popped.fetch_add(1, std::memory_order_relaxed);
                    }
                    return;
                }
                if (std::chrono::steady_clock::now() > deadline) {
                    timed_out.store(true);
                    return;
                }
                std::this_thread::yield();
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    CHECK_FALSE(timed_out.load());
    CHECK_EQ(popped.load(), kTotal);

    std::size_t duplicated = 0;
    std::size_t missing = 0;
    for (const auto& hit : hits) {
        const int count = hit.load(std::memory_order_relaxed);
        if (count == 0) {
            ++missing;
        } else if (count > 1) {
            ++duplicated;
        }
    }
    CHECK_EQ(missing, std::size_t{0});
    CHECK_EQ(duplicated, std::size_t{0});
    CHECK_EQ(queue.size(), std::size_t{0});

    check::end("multi_producer_multi_consumer");
}

// ---------------------------------------------------------------------------
// 7. 单生产者 + 多消费者（验证"抢"的行为对称）
// ---------------------------------------------------------------------------
void test_one_producer_many_consumers() {
    constexpr int kConsumers = 3;
    constexpr int kItems = 30000;
    check::begin("one_producer_many_consumers");

    MpmcQueue<int, 256> queue;
    std::atomic<int> produced_done{0};
    std::atomic<int> sum{0};
    std::atomic<bool> timed_out{false};

    std::thread producer([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (int i = 0; i < kItems; ++i) {
            while (!queue.try_push(1)) {
                if (std::chrono::steady_clock::now() > deadline) {
                    timed_out.store(true);
                    produced_done.store(1, std::memory_order_release);
                    return;
                }
                std::this_thread::yield();
            }
        }
        produced_done.store(1, std::memory_order_release);
    });

    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (int c = 0; c < kConsumers; ++c) {
        consumers.emplace_back([&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            int local = 0;
            for (;;) {
                int value = 0;
                if (queue.try_pop(value)) {
                    local += value;
                    continue;
                }
                if (produced_done.load(std::memory_order_acquire) != 0) {
                    while (queue.try_pop(value)) {
                        local += value;
                    }
                    break;
                }
                if (std::chrono::steady_clock::now() > deadline) {
                    timed_out.store(true);
                    break;
                }
                std::this_thread::yield();
            }
            sum.fetch_add(local, std::memory_order_relaxed);
        });
    }

    producer.join();
    for (auto& th : consumers) {
        th.join();
    }

    CHECK_FALSE(timed_out.load());
    CHECK_EQ(sum.load(), kItems);
    check::end("one_producer_many_consumers");
}

// ---------------------------------------------------------------------------
// 8. 析构：队列里还剩元素时，必须把它们销毁
//    用「构造/析构计数」验证，比看内存泄漏报告更直接。
// ---------------------------------------------------------------------------
struct Tracked {
    static std::atomic<int> &alive() {
        static std::atomic<int> counter{0};
        return counter;
    }

    int value = 0;

    explicit Tracked(int v = 0) : value(v) { alive().fetch_add(1); }
    Tracked(const Tracked &other) : value(other.value) { alive().fetch_add(1); }
    Tracked(Tracked &&other) noexcept : value(other.value) { alive().fetch_add(1); }
    Tracked &operator=(const Tracked &) = default;
    Tracked &operator=(Tracked &&) noexcept = default;
    ~Tracked() { alive().fetch_sub(1); }
};

void test_destructor_cleans_remaining() {
    check::begin("destructor_cleans_remaining");

    // 满队列直接析构
    Tracked::alive().store(0);
    {
        MpmcQueue<Tracked, 8> q;
        for (int i = 0; i < 8; ++i) {
            CHECK_TRUE(q.try_push(Tracked(i)));
        }
        CHECK_EQ(Tracked::alive().load(), 8); // 8 个在队列里
    }
    CHECK_EQ(Tracked::alive().load(), 0); // 析构必须清零

    // 半满：push 5、pop 2、析构 → 剩下 3 个要被销毁
    Tracked::alive().store(0);
    {
        MpmcQueue<Tracked, 8> q;
        for (int i = 0; i < 5; ++i) {
            CHECK_TRUE(q.try_push(Tracked(i)));
        }
        Tracked out;
        CHECK_TRUE(q.try_pop(out));
        CHECK_TRUE(q.try_pop(out));
    }
    CHECK_EQ(Tracked::alive().load(), 0);

    check::end("destructor_cleans_remaining");
}

static_assert(!std::is_copy_constructible_v<MpmcQueue<int, 8>>, "不可拷贝");
static_assert(MpmcQueue<int, 8>::capacity() == 8, "capacity() 应等于模板参数");

}  // namespace

int main() {
    test_pop_on_empty();
    test_fifo_order();
    test_capacity_boundary();
    test_wraparound();
    test_non_trivial_type();
    test_multi_producer_multi_consumer();
    test_one_producer_many_consumers();
    test_destructor_cleans_remaining();

    return check::summary();
}
