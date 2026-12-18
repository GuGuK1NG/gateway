// SPDX-License-Identifier: MIT
//
//  SpscQueue —— 单生产者 / 单消费者 有界无锁队列
//
// 【并发契约】
//   * 允许 1 个线程调用 try_push，1 个线程调用 try_pop，两者可同时进行。
//   * 多个生产者、或多个消费者并发调用 → 未定义行为（这不是 MPMC 队列）。
//   * size() 可在任意线程调用，但只是瞬时快照，不保证与其他线程的操作有先后关系。
//     它的用途是监控和调试，**不要用它判断“有没有数据”，更不要用它做同步**。
//
// 【失败语义】
//   * try_push：队列满 → 返回 false，不阻塞、不覆盖旧元素。
//   * try_pop ：队列空 → 返回 false，且**不修改 out**。
//   * 这两种失败都是正常控制流，不是错误。调用方自己决定自旋、丢帧还是回退。
//
// 【复杂度】try_push / try_pop / size 均 O(1)，且不做任何堆分配。
//
// 【元素要求】T 需可移动构造（或可拷贝构造），并需可移动赋值（或可拷贝赋值）——
//            try_pop 的实现是 `out = std::move(*slot)`，要求赋值运算符。
//            push 成功即取得所有权。
//
// 【容量语义】capacity() == Capacity，队列最多同时容纳 Capacity 个元素。
//
// 【实现要点】
//   * 两个游标是**单调递增的累计计数**，永不复位；下标用 `& (Capacity-1)` 求得。
//   * 每个游标只有一个写者（生产者写 tail_、消费者写 head_），
//     所以不需要 CAS，一条 store 就够。
//   * 满 = tail - head == Capacity；空 = head == tail。
//

#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace gateway::base
{

    template <typename T, std::size_t Capacity>
    class SpscQueue
    {
        static_assert(Capacity >= 2, "Capacity 至少为 2");
        static_assert((Capacity & (Capacity - 1)) == 0,
                      "Capacity 必须是 2 的幂 —— 用位掩码代替取模");
        static_assert(std::is_move_constructible_v<T> || std::is_copy_constructible_v<T>,
                      "T 必须可移动构造或可拷贝构造（try_push 要构造元素）");
        static_assert(std::is_move_assignable_v<T> || std::is_copy_assignable_v<T>,
                      "T 必须可移动赋值或可拷贝赋值（try_pop 要执行 out = std::move(*slot)）");

    public:
        SpscQueue() = default;

        /// 析构时把缓冲区里还没被 pop 走的元素析构掉，否则泄漏。
        ~SpscQueue()
        {
            std::size_t head = head_.load(std::memory_order_relaxed);
            const std::size_t tail = tail_.load(std::memory_order_relaxed);
            for (; head != tail; ++head)
            {
                slot_at(head)->~T();
            }
        }

        SpscQueue(const SpscQueue &) = delete;
        SpscQueue &operator=(const SpscQueue &) = delete;
        SpscQueue(SpscQueue &&) = delete;
        SpscQueue &operator=(SpscQueue &&) = delete;

        /// 拷贝入队。队列满返回 false，不阻塞。
        ///
        /// 线程安全：只能由「生产者线程」调用。
        bool try_push(const T &value)
        {
            const std::size_t tail = tail_.load(std::memory_order_relaxed);
            const std::size_t head = head_.load(std::memory_order_acquire);
            if (tail - head >= Capacity)
            {
                return false; // 满
            }

            ::new (static_cast<void *>(&buf_[tail & (Capacity - 1)])) T(value);

            tail_.store(tail + 1, std::memory_order_release);
            return true;
        }

        /// 移动入队。语义同 try_push(const T&)。
        bool try_push(T &&value)
        {
            const std::size_t tail = tail_.load(std::memory_order_relaxed);
            const std::size_t head = head_.load(std::memory_order_acquire);
            if (tail - head >= Capacity)
            {
                return false; // 满
            }

            ::new (static_cast<void *>(&buf_[tail & (Capacity - 1)])) T(std::move(value));

            tail_.store(tail + 1, std::memory_order_release);
            return true;
        }

        /// 出队。队列空返回 false，且不改动 out。
        ///
        /// 线程安全：只能由「消费者线程」调用。
        bool try_pop(T &out)
        {
            const std::size_t head = head_.load(std::memory_order_relaxed);
            const std::size_t tail = tail_.load(std::memory_order_acquire);

            if (head == tail)
            {
                return false; // 空
            }

            T *slot = slot_at(head);
            out = std::move(*slot); // 先 move 出来
            slot->~T();             // 再手动析构槽位

            head_.store(head + 1, std::memory_order_release); // 释放槽位
            return true;
        }

        /// 当前元素个数（瞬时快照，仅供监控/调试）。
        std::size_t size() const noexcept
        {
            const auto tail = tail_.load(std::memory_order_relaxed);
            const auto head = head_.load(std::memory_order_relaxed);
            return tail - head;
        }

        static constexpr std::size_t capacity() noexcept { return Capacity; }

    private:
        alignas(64) std::atomic<std::size_t> head_{0}; // 消费者写，生产者读
        alignas(64) std::atomic<std::size_t> tail_{0}; // 生产者写，消费者读

        using Storage = std::aligned_storage_t<sizeof(T), alignof(T)>;
        Storage buf_[Capacity];

        T *slot_at(std::size_t idx) noexcept
        {
            return std::launder(reinterpret_cast<T *>(&buf_[idx & (Capacity - 1)]));
        }
    };

} // namespace gateway::base
