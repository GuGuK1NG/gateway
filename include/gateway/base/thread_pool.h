// SPDX-License-Identifier: MIT
//
//  ThreadPool —— 固定线程数的任务池，任务队列用无锁 MPMC
//
// 【任务】
//   * 任何可调用对象，签名等价于 void()。
//   * 内部用 std::function<void()> 做类型擦除，所以捕获的东西需要可拷贝/可移动。
//
// 【并发契约】
//   * submit() 线程安全，可被多个线程同时调用。
//   * 任务之间的执行顺序**不保证**（多 worker 并发取任务）。
//   * shutdown() **不可**与 submit() 并发调用（生命周期只能由控制线程管理）。
//
// 【失败语义】
//   * Policy::Block      → 队列满时阻塞，直到有空间；不返回 false。
//   * Policy::Drop       → 队列满时立即返回 false，任务丢弃，rejected 计数 +1。
//   * Policy::CallerRuns → 队列满时在**调用线程**里直接执行，返回 true。
//   * shutdown() 之后 submit() 一律返回 false。
//
// 【生命周期】
//   * shutdown()：停止接收新任务 → 等队列排空 → join 所有 worker。
//   * 析构函数等价于调用一次 shutdown()，不能丢任务。
//   * shutdown() 幂等。
//
// 【空闲策略】
//   * worker 空闲时：自旋 32 次 → yield → sleep 100µs，**不使用条件变量**。
//   * 好处：提交/取任务的热路径上一把锁都没有。
//   * 代价：最长约 100µs 的唤醒延迟。
//
// 【异常】
//   * 任务抛出的异常被 worker 捕获并计入 stats().failed，不影响其它任务，
//     也不允许异常逃出 worker 线程（否则 std::terminate）。
//

#pragma once

#include "gateway/base/mpmc_queue.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#  include <immintrin.h>
#endif

namespace gateway::base
{

    template <std::size_t Capacity = 1024>
    class ThreadPool
    {
    public:
        enum class Policy
        {
            Block,
            Drop,
            CallerRuns,
        };

        struct Options
        {
            std::size_t threads = 4;
            Policy policy = Policy::Block;
        };

        struct Stats
        {
            std::size_t submitted = 0;      // 收到的任务数（含被拒/内联执行的）
            std::size_t executed = 0;       // 跑完的任务数
            std::size_t rejected = 0;       // 被丢弃的任务数
            std::size_t failed = 0;         // 抛异常的任务数
            std::size_t worker_threads = 0; // 当前存活的 worker 数
        };

        explicit ThreadPool(Options options = Options{})
            : options_(options)
        {
            if (options_.threads == 0)
            {
                options_.threads = 1;
            }

            workers_.reserve(options_.threads);
            for (std::size_t i = 0; i < options_.threads; ++i)
            {
                workers_.emplace_back([this]
                                      { worker_loop(); });
            }
            worker_threads_.store(workers_.size(), std::memory_order_relaxed);
        }

        ~ThreadPool()
        {
            shutdown(); // 析构即关停，保证不丢任务
        }

        ThreadPool(const ThreadPool &) = delete;
        ThreadPool &operator=(const ThreadPool &) = delete;
        ThreadPool(ThreadPool &&) = delete;
        ThreadPool &operator=(ThreadPool &&) = delete;

        /// 提交任务。返回值含义见文件头的【失败语义】。
        template <typename F>
        bool submit(F &&task)
        {
            if (stop_.load(std::memory_order_acquire))
            {
                return false; // 已关停
            }

            submitted_.fetch_add(1, std::memory_order_relaxed);

            // 先把任务包成统一类型，后面三种策略都操作它
            std::function<void()> job(std::forward<F>(task));

            switch (options_.policy)
            {
            case Policy::Block:
                push_blocking(std::move(job));
                return true;

            case Policy::Drop:
                if (!tasks_.try_push(std::move(job)))
                {
                    rejected_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                return true;

            case Policy::CallerRuns:
                if (!tasks_.try_push(std::move(job)))
                {
                    run_task(job); // 兜底：在调用线程里跑完
                }
                return true;
            }
            return false;
        }

        /// 停止接收 → 排空队列 → join。幂等。
        void shutdown()
        {
            // 先置停止标志：worker 看到它之后，取不到任务就会退出。
            // 注意不能先 join 再置位 —— 那样 worker 永远看不到停止信号。
            stop_.store(true, std::memory_order_release);

            for (auto &worker : workers_)
            {
                if (worker.joinable())
                {
                    worker.join();
                }
            }
            workers_.clear();
            worker_threads_.store(0, std::memory_order_relaxed);
        }

        bool running() const noexcept
        {
            return !stop_.load(std::memory_order_acquire);
        }

        Stats stats() const noexcept
        {
            Stats result;
            result.submitted = submitted_.load(std::memory_order_relaxed);
            result.executed = executed_.load(std::memory_order_relaxed);
            result.rejected = rejected_.load(std::memory_order_relaxed);
            result.failed = failed_.load(std::memory_order_relaxed);
            result.worker_threads = worker_threads_.load(std::memory_order_relaxed);
            return result;
        }

        static constexpr std::size_t queue_capacity() noexcept { return Capacity; }

    private:
        /// 自旋微指令：让出流水线但不进内核
        static void cpu_relax() noexcept
        {
#if defined(__x86_64__) || defined(__i386__)
            _mm_pause();
#elif defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#else
            std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
        }

        /// 空转 → yield → sleep 的三级退避
        static void backoff(unsigned &stage) noexcept
        {
            if (stage < 32)
            {
                ++stage;
                cpu_relax();
            }
            else if (stage < 64)
            {
                ++stage;
                std::this_thread::yield();
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }

        /// 执行一个任务。异常必须在这里被吃掉，不能逃出 worker。
        void run_task(std::function<void()> &job) noexcept
        {
            try
            {
                job();
                executed_.fetch_add(1, std::memory_order_relaxed);
            }
            catch (...)
            {
                failed_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        /// Block 策略：满了就退避重试，直到塞进去
        void push_blocking(std::function<void()> job)
        {
            unsigned stage = 0;
            for (;;)
            {
                // 注意：try_push 失败时不会移动 job（MpmcQueue 的契约保证），
                // 所以这里可以放心反复重试。
                if (tasks_.try_push(std::move(job)))
                {
                    return;
                }
                backoff(stage);
            }
        }

        /// worker 主循环
        void worker_loop()
        {
            unsigned stage = 0;
            for (;;)
            {
                std::function<void()> job;
                if (tasks_.try_pop(job))
                {
                    run_task(job);
                    stage = 0; // 有活干，重置退避
                    continue;
                }

                // 取不到任务。如果已经停止接收新任务，就说明真的空了 → 退出。
                if (stop_.load(std::memory_order_acquire))
                {
                    return;
                }

                backoff(stage);
            }
        }

        Options options_;

        MpmcQueue<std::function<void()>, Capacity> tasks_; // 任务队列（无锁）
        std::vector<std::thread> workers_;                  // worker 容器
        std::atomic<bool> stop_{false};                     // 停止标志

        // 统计计数器：各自独立原子，不共用一把锁
        std::atomic<std::size_t> submitted_{0};
        std::atomic<std::size_t> executed_{0};
        std::atomic<std::size_t> rejected_{0};
        std::atomic<std::size_t> failed_{0};
        std::atomic<std::size_t> worker_threads_{0};
    };

} // namespace gateway::base
