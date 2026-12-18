// SPDX-License-Identifier: MIT
//
//  MpmcQueue —— 多生产者 / 多消费者 有界无锁队列（Vyukov 有界队列）
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  进度：Step 3 完成（CAS + 有符号差）。                              │
//  │  try_push / try_pop 都是抢占循环；位置计数器用 compare_exchange。   │
//  │  待办：析构函数清理残留元素。                                       │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【并发契约】
//   * 任意数量的生产者可并发 try_push，任意数量的消费者可并发 try_pop。
//   * 无锁（lock-free）但不是 wait-free：单个线程可能一直重试，
//     但系统整体总有线程能推进。
//   * size() 在并发下是近似值，仅供监控，不要用来做同步。
//
// 【失败语义】
//   * try_push 返回 false：队列满。
//   * try_pop  返回 false：队列空，且**不修改 out**。
//   * 内部 CAS 失败会重试，不会因此返回 false。
//   * **try_push 失败时不会移动/拷贝 value** —— 调用方可以放心反复重试
//     （ThreadPool 的 Block 策略依赖这条）。
//
// 【复杂度】平均 O(1)；CAS 竞争时重试。不做堆分配。
//
// 【元素要求】T 需可移动构造（或可拷贝构造），并需可移动赋值（或可拷贝赋值）。
//
// 【容量语义】capacity() == Capacity；最多同时容纳 Capacity 个元素。
//
// 【状态机】
//   * cell.sequence 表示「这一格当前属于第几轮」。
//   * 生产者：sequence == pos          → 可写；写完后 sequence = pos + 1。
//   * 消费者：sequence == pos + 1      → 可读；读完后 sequence = pos + Capacity。
//   * CAS 失败时会把真实值写回 pos，所以失败分支不需要重新 load。
//

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace gateway::base
{

    template <typename T, std::size_t Capacity>
    class MpmcQueue
    {
        static_assert(Capacity >= 2, "Capacity 至少为 2");
        static_assert((Capacity & (Capacity - 1)) == 0, "Capacity 必须是 2 的幂");
        static_assert(std::is_move_constructible_v<T> || std::is_copy_constructible_v<T>,
                      "T 必须可移动构造或可拷贝构造");
        static_assert(std::is_move_assignable_v<T> || std::is_copy_assignable_v<T>,
                      "T 必须可移动赋值或可拷贝赋值");

    public:
        /// 把每一格的序号初始化成它的下标 —— 算法的初始状态，漏了就全错。
        MpmcQueue()
        {
            for (std::size_t i = 0; i < Capacity; ++i)
            {
                buffer_[i].sequence.store(i, std::memory_order_relaxed);
            }
        }

        ~MpmcQueue()
        {
            std::size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
            const std::size_t end = enqueue_pos_.load(std::memory_order_relaxed);
            for (; pos != end; ++pos)
            {
                std::launder(reinterpret_cast<T *>(&buffer_[pos & kMask].data))->~T();
            }
        }

        MpmcQueue(const MpmcQueue &) = delete;
        MpmcQueue &operator=(const MpmcQueue &) = delete;
        MpmcQueue(MpmcQueue &&) = delete;
        MpmcQueue &operator=(MpmcQueue &&) = delete;

        /// 拷贝入队。队列满返回 false。
        bool try_push(const T &value)
        {
            std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);

            for (;;)
            {
                Cell &cell = buffer_[pos & kMask];
                const std::size_t seq = cell.sequence.load(std::memory_order_acquire);
                const std::intptr_t dif =
                    static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);

                if (dif == 0)
                {
                    // 这一格轮到我，抢下来。成功时 pos 不变，cell 仍然指向我的格子。
                    if (enqueue_pos_.compare_exchange_weak(pos, pos + 1,
                                                           std::memory_order_relaxed,
                                                           std::memory_order_relaxed))
                    {
                        ::new (static_cast<void *>(&cell.data)) T(value);
                        cell.sequence.store(pos + 1, std::memory_order_release);
                        return true;
                    }
                    // 失败：pos 已被 CAS 改写为最新值，直接进入下一轮
                }
                else if (dif < 0)
                {
                    return false; // 满：这一格还停在上一圈
                }
                else
                {
                    pos = enqueue_pos_.load(std::memory_order_relaxed); // 有人抢在我前面
                }
            }
        }

        /// 移动入队。
        bool try_push(T &&value)
        {
            std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);

            for (;;)
            {
                Cell &cell = buffer_[pos & kMask];
                const std::size_t seq = cell.sequence.load(std::memory_order_acquire);
                const std::intptr_t dif =
                    static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);

                if (dif == 0)
                {
                    if (enqueue_pos_.compare_exchange_weak(pos, pos + 1,
                                                           std::memory_order_relaxed,
                                                           std::memory_order_relaxed))
                    {
                        ::new (static_cast<void *>(&cell.data)) T(std::move(value));
                        cell.sequence.store(pos + 1, std::memory_order_release);
                        return true;
                    }
                }
                else if (dif < 0)
                {
                    return false; // 满
                }
                else
                {
                    pos = enqueue_pos_.load(std::memory_order_relaxed);
                }
            }
        }

        /// 出队。队列空返回 false，且不改动 out。
        bool try_pop(T &out)
        {
            std::size_t pos = dequeue_pos_.load(std::memory_order_relaxed);

            for (;;)
            {
                Cell &cell = buffer_[pos & kMask];
                const std::size_t seq = cell.sequence.load(std::memory_order_acquire);
                // 消费者等的是 pos + 1：生产者写完才会把序号改成 pos+1。
                const std::intptr_t dif =
                    static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1);

                if (dif == 0)
                {
                    if (dequeue_pos_.compare_exchange_weak(pos, pos + 1,
                                                           std::memory_order_relaxed,
                                                           std::memory_order_relaxed))
                    {
                        T *slot = std::launder(reinterpret_cast<T *>(&cell.data));
                        out = std::move(*slot); // 先 move 出去
                        slot->~T();             // 再析构

                        // 把格子让给下一圈的生产者：pos + Capacity
                        cell.sequence.store(pos + Capacity, std::memory_order_release);
                        return true;
                    }
                }
                else if (dif < 0)
                {
                    return false; // 空：生产者还没写就绪
                }
                else
                {
                    pos = dequeue_pos_.load(std::memory_order_relaxed);
                }
            }
        }

        /// 当前元素个数（近似快照，仅供监控）。
        std::size_t size() const noexcept
        {
            const auto enq = enqueue_pos_.load(std::memory_order_relaxed);
            const auto deq = dequeue_pos_.load(std::memory_order_relaxed);
            return enq - deq;
        }

        static constexpr std::size_t capacity() noexcept { return Capacity; }

    private:
        static constexpr std::size_t kMask = Capacity - 1;

        using Storage = std::aligned_storage_t<sizeof(T), alignof(T)>;

        struct Cell
        {
            std::atomic<std::size_t> sequence{0};
            Storage data;
        };

        Cell buffer_[Capacity];

        alignas(64) std::atomic<std::size_t> enqueue_pos_{0};
        alignas(64) std::atomic<std::size_t> dequeue_pos_{0};
    };

} // namespace gateway::base
