// ThreadPool 验收测试
//
// 现状：thread_pool.h 里是桩，这些用例应该是红的。
// 目标：让本文件全绿。
//
// 跑法：
//   cmake --build ~/build/debug -j4
//   ~/build/debug/tests/test_thread_pool

#include "gateway/base/thread_pool.h"

#include "check.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <thread>
#include <type_traits>

using gateway::base::ThreadPool;

namespace {

/// 轮询等待计数器达到目标值，超时返回 false（防止桩实现把测试挂死）
bool wait_at_least(const std::atomic<int>& counter, int target, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (counter.load() < target) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// ---------------------------------------------------------------------------
// 1. 所有任务都执行，且 shutdown 会把队列排空（不丢任务）
// ---------------------------------------------------------------------------
void test_runs_all_and_drains() {
    check::begin("runs_all_and_drains");

    ThreadPool<64>::Options opts;
    opts.threads = 4;
    opts.policy = ThreadPool<64>::Policy::Block;
    ThreadPool<64> pool(opts);

    constexpr int kTasks = 200;
    std::atomic<int> ran{0};
    for (int i = 0; i < kTasks; ++i) {
        CHECK_TRUE(pool.submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }));
    }

    pool.shutdown(); // 必须等这 200 个跑完才返回
    CHECK_EQ(ran.load(), kTasks);
    CHECK_FALSE(pool.running());

    // shutdown 之后不能再接收
    CHECK_FALSE(pool.submit([] {}));

    check::end("runs_all_and_drains");
}

// ---------------------------------------------------------------------------
// 2. 真的能并行：4 个任务同时在里面才算过
// ---------------------------------------------------------------------------
void test_executes_in_parallel() {
    check::begin("executes_in_parallel");

    ThreadPool<64>::Options opts;
    opts.threads = 4;
    ThreadPool<64> pool(opts);

    constexpr int kTasks = 4;
    std::atomic<int> arrived{0};
    std::atomic<int> peak{0};

    for (int i = 0; i < kTasks; ++i) {
        CHECK_TRUE(pool.submit([&arrived, &peak] {
            const int now = arrived.fetch_add(1) + 1;
            int prev = peak.load();
            while (now > prev && !peak.compare_exchange_weak(prev, now)) {
            }
            // 等到 4 个任务都在跑 —— worker 少于 4 个时这里会超时退出
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (arrived.load() < kTasks) {
                if (std::chrono::steady_clock::now() > deadline) {
                    return;
                }
                std::this_thread::yield();
            }
        }));
    }

    CHECK_TRUE(wait_at_least(arrived, kTasks));
    CHECK_EQ(peak.load(), kTasks); // 同时在里面跑的最大数量
    pool.shutdown();

    check::end("executes_in_parallel");
}

// ---------------------------------------------------------------------------
// 3. Drop 策略：队列满时立即返回 false
// ---------------------------------------------------------------------------
void test_drop_policy() {
    check::begin("drop_policy");

    ThreadPool<4>::Options opts;
    opts.threads = 2;
    opts.policy = ThreadPool<4>::Policy::Drop;
    ThreadPool<4> pool(opts);

    std::atomic<bool> release{false};
    std::atomic<int> busy{0};

    // 用两个长任务把 worker 全占住
    for (int i = 0; i < 2; ++i) {
        CHECK_TRUE(pool.submit([&busy, &release] {
            busy.fetch_add(1);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }));
    }
    CHECK_TRUE(wait_at_least(busy, 2));

    // 队列容量 4，填满
    for (int i = 0; i < 4; ++i) {
        CHECK_TRUE(pool.submit([] {}));
    }
    // 第 5 个必须被拒
    CHECK_FALSE(pool.submit([] {}));

    release.store(true, std::memory_order_release);
    pool.shutdown();

    check::end("drop_policy");
}

// ---------------------------------------------------------------------------
// 4. CallerRuns 策略：满时在调用线程里执行
// ---------------------------------------------------------------------------
void test_caller_runs_policy() {
    check::begin("caller_runs_policy");

    ThreadPool<4>::Options opts;
    opts.threads = 2;
    opts.policy = ThreadPool<4>::Policy::CallerRuns;
    ThreadPool<4> pool(opts);

    std::atomic<bool> release{false};
    std::atomic<int> busy{0};
    for (int i = 0; i < 2; ++i) {
        CHECK_TRUE(pool.submit([&busy, &release] {
            busy.fetch_add(1);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }));
    }
    CHECK_TRUE(wait_at_least(busy, 2));

    for (int i = 0; i < 4; ++i) {
        CHECK_TRUE(pool.submit([] {}));
    }

    const std::thread::id caller_id = std::this_thread::get_id();
    std::atomic<bool> ran_on_caller{false};
    CHECK_TRUE(pool.submit([&ran_on_caller, caller_id] {
        ran_on_caller.store(std::this_thread::get_id() == caller_id, std::memory_order_release);
    }));

    CHECK_TRUE(ran_on_caller.load(std::memory_order_acquire)); // 必须在调用线程同步执行完

    release.store(true, std::memory_order_release);
    pool.shutdown();

    check::end("caller_runs_policy");
}

// ---------------------------------------------------------------------------
// 5. 异常隔离：一个任务抛异常，不能带走 worker，也不能影响后续任务
//    用 1 个 worker，这样 worker 死了第二个任务就永远跑不到。
// ---------------------------------------------------------------------------
void test_exception_isolation() {
    check::begin("exception_isolation");

    ThreadPool<64>::Options opts;
    opts.threads = 1;
    ThreadPool<64> pool(opts);

    std::atomic<int> ran{0};
    CHECK_TRUE(pool.submit([&ran] {
        ran.fetch_add(1);
        throw std::runtime_error("boom");
    }));
    CHECK_TRUE(pool.submit([&ran] { ran.fetch_add(1); }));

    CHECK_TRUE(wait_at_least(ran, 2));
    CHECK_EQ(pool.stats().failed, std::size_t{1});

    pool.shutdown();
    check::end("exception_isolation");
}

// ---------------------------------------------------------------------------
// 6. 析构即 shutdown：作用域结束时不能丢任务
// ---------------------------------------------------------------------------
void test_destructor_drains() {
    check::begin("destructor_drains");

    ThreadPool<64>::Options opts;
    opts.threads = 3;
    constexpr int kTasks = 200;
    std::atomic<int> ran{0};

    {
        ThreadPool<64> pool(opts);
        for (int i = 0; i < kTasks; ++i) {
            CHECK_TRUE(pool.submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }));
        }
    } // 析构必须等全部跑完

    CHECK_EQ(ran.load(), kTasks);
    check::end("destructor_drains");
}

// ---------------------------------------------------------------------------
// 7. 统计
// ---------------------------------------------------------------------------
void test_stats() {
    check::begin("stats");

    ThreadPool<64>::Options opts;
    opts.threads = 2;
    ThreadPool<64> pool(opts);

    std::atomic<int> ran{0};
    for (int i = 0; i < 50; ++i) {
        CHECK_TRUE(pool.submit([&ran] { ran.fetch_add(1); }));
    }
    CHECK_TRUE(wait_at_least(ran, 50));
    pool.shutdown();

    const auto stats = pool.stats();
    CHECK_EQ(stats.submitted, std::size_t{50});
    CHECK_EQ(stats.executed, std::size_t{50});
    CHECK_EQ(stats.rejected, std::size_t{0});
    CHECK_EQ(stats.failed, std::size_t{0});

    check::end("stats");
}

static_assert(!std::is_copy_constructible_v<ThreadPool<16>>, "线程池不可拷贝");

} // namespace

int main() {
    test_runs_all_and_drains();
    test_executes_in_parallel();
    test_drop_policy();
    test_caller_runs_policy();
    test_exception_isolation();
    test_destructor_drains();
    test_stats();

    return check::summary();
}
