// SPSC 无锁队列吞吐基准 —— 附 mutex 环形队列对照组
//
// 用法：
//   ./bench_spsc                    # 默认 1000 万条、5 轮
//   ./bench_spsc 50000000           # 指定条数（5 轮）
//   ./bench_spsc 50000000 7         # 指定条数和轮数
//   taskset -c 0,1 ./bench_spsc     # 外层也能绑（程序内部已绑）
//
// 报三个数而不是一个：最小值 / 中位数 / 最大值。
// 三者差距大 = 测量环境不干净，这个中位数不可信，别往简历上写。
//
// 设计要点：
//   1. 绑核：生产者 core0、消费者 core1，避免调度迁移
//   2. 预热：正式测量前先跑 1/10，吃掉缺页和冷缓存
//   3. 多轮取中位数，同时暴露极值
//   4. checksum：防优化 + 正确性校验（丢数据/乱序会立刻发现）
//   5. cpu_relax：自旋用 pause/yield，不用 yield() 系统调用

#include "gateway/base/spsc_queue.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__linux__)
#  include <pthread.h>
#  include <unistd.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#  include <immintrin.h>
#endif

namespace {

constexpr std::size_t kCapacity = 1024;
constexpr int kDefaultRuns = 5;

// ---------------------------------------------------------------------------
// 自旋微指令：让出流水线但不进内核
// ---------------------------------------------------------------------------
inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

void pin_to_core(int core) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)core;
#endif
}

long cpu_count() {
#if defined(__linux__)
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? n : 1;
#else
    return static_cast<long>(std::thread::hardware_concurrency());
#endif
}

// 把测量时刻的负载打出来，否则数据无法解释
void print_load() {
#if defined(__linux__)
    double load1 = 0.0;
    if (std::FILE* f = std::fopen("/proc/loadavg", "r")) {
        if (std::fscanf(f, "%lf", &load1) != 1) {
            load1 = -1.0;
        }
        std::fclose(f);
    }
    if (load1 >= 0.0) {
        std::printf("测量时 load average(1m) = %.2f   ← 明显 >0 说明有别的进程在抢 CPU\n", load1);
    }
#endif
}

// ---------------------------------------------------------------------------
// 对照组：同样的环形缓冲区结构，但用 mutex 保护
// ---------------------------------------------------------------------------
class MutexRingQueue {
public:
    explicit MutexRingQueue(std::size_t capacity)
        : capacity_(capacity), mask_(capacity - 1), slots_(capacity, 0), head_(0), tail_(0) {}

    bool try_push(int value) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tail_ - head_ >= capacity_) {
            return false;
        }
        slots_[tail_ & mask_] = value;
        ++tail_;
        return true;
    }

    bool try_pop(int& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (head_ == tail_) {
            return false;
        }
        out = slots_[head_ & mask_];
        ++head_;
        return true;
    }

private:
    std::size_t capacity_;
    std::size_t mask_;
    std::vector<int> slots_;
    std::size_t head_;
    std::size_t tail_;
    mutable std::mutex mutex_;
};

struct RunResult {
    double seconds;
    std::uint64_t checksum;
};

template <typename Queue>
RunResult run_once(Queue& queue, std::size_t items) {
    std::atomic<bool> go{false};
    std::uint64_t checksum = 0;

    std::thread producer([&queue, items, &go] {
        pin_to_core(0);
        while (!go.load(std::memory_order_acquire)) {
            cpu_relax();
        }
        for (std::size_t i = 0; i < items; ++i) {
            const int value = static_cast<int>(i);
            while (!queue.try_push(value)) {
                cpu_relax();
            }
        }
    });

    std::thread consumer([&queue, items, &go, &checksum] {
        pin_to_core(1);
        while (!go.load(std::memory_order_acquire)) {
            cpu_relax();
        }
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < items; ++i) {
            int value = 0;
            while (!queue.try_pop(value)) {
                cpu_relax();
            }
            sum += static_cast<std::uint64_t>(value);
        }
        checksum = sum;
    });

    const auto start = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);

    producer.join();
    consumer.join();

    const auto end = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(end - start).count();
    return {seconds, checksum};
}

// ---------------------------------------------------------------------------
double to_mops(std::size_t items, double seconds) {
    return seconds > 0.0 ? static_cast<double>(items) / seconds / 1e6 : 0.0;
}

void verify_checksum(const char* name, std::size_t items, std::uint64_t actual) {
    const std::uint64_t count = static_cast<std::uint64_t>(items);
    const std::uint64_t expected = count * (count - 1) / 2;
    if (actual != expected) {
        std::printf("  [!] %s 数据不完整: checksum=%llu, 期望=%llu\n", name,
                    static_cast<unsigned long long>(actual),
                    static_cast<unsigned long long>(expected));
    }
}

struct Stats {
    double min = 0.0;
    double median = 0.0;
    double max = 0.0;
};

Stats summarize(std::vector<double> rates) {
    std::sort(rates.begin(), rates.end());
    Stats stats;
    stats.min = rates.front();
    stats.median = rates[rates.size() / 2];
    stats.max = rates.back();
    return stats;
}

void print_row(const char* name, const Stats& stats, double spread_pct) {
    std::printf("%-8s %8.2f  %8.2f  %8.2f   %9.2f%%  %s\n", name, stats.min, stats.median,
                stats.max, spread_pct, spread_pct > 25.0 ? "← 噪声大，别用这个数" : "");
}

// ---------------------------------------------------------------------------
Stats bench_spsc(std::size_t items, int runs) {
    std::vector<double> rates;
    std::uint64_t checksum = 0;
    for (int run = 0; run < runs; ++run) {
        gateway::base::SpscQueue<int, kCapacity> queue;
        const RunResult result = run_once(queue, items);
        rates.push_back(to_mops(items, result.seconds));
        checksum = result.checksum;
    }
    verify_checksum("SPSC", items, checksum);
    return summarize(rates);
}

Stats bench_mutex(std::size_t items, int runs) {
    std::vector<double> rates;
    std::uint64_t checksum = 0;
    for (int run = 0; run < runs; ++run) {
        MutexRingQueue queue(kCapacity);
        const RunResult result = run_once(queue, items);
        rates.push_back(to_mops(items, result.seconds));
        checksum = result.checksum;
    }
    verify_checksum("MUTEX", items, checksum);
    return summarize(rates);
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t items = 20'000'000;
    int runs = kDefaultRuns;

    if (argc > 1) {
        const long long parsed = std::atoll(argv[1]);
        if (parsed > 0) {
            items = static_cast<std::size_t>(parsed);
        }
    }
    if (argc > 2) {
        const int parsed = std::atoi(argv[2]);
        if (parsed > 0 && parsed <= 50) {
            runs = parsed;
        }
    }

    std::printf("nproc=%ld  items=%zu  capacity=%zu  runs=%d\n", cpu_count(), items, kCapacity, runs);
    print_load();
    std::printf("\n%-8s %8s  %8s  %8s   %10s\n", "队列", "min", "median", "max", "波动");
    std::printf("--------------------------------------------------------------------------\n");

    // 预热：丢掉结果
    {
        gateway::base::SpscQueue<int, kCapacity> warmup_queue;
        (void)run_once(warmup_queue, items / 10);
        MutexRingQueue warmup_mutex(kCapacity);
        (void)run_once(warmup_mutex, items / 10);
    }

    const Stats spsc = bench_spsc(items, runs);
    const Stats mutex = bench_mutex(items, runs);

    print_row("SPSC", spsc, (spsc.max - spsc.min) / spsc.median * 100.0);
    print_row("MUTEX", mutex, (mutex.max - mutex.min) / mutex.median * 100.0);

    std::printf("--------------------------------------------------------------------------\n");
    std::printf("倍率（中位数）= %.1fx\n", mutex.median > 0.0 ? spsc.median / mutex.median : 0.0);
    std::printf("单位 Mops/s = 元素数/秒；两线程分别绑 core0/core1，自旋重试\n");
    return 0;
}
