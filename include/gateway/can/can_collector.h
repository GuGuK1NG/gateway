// SPDX-License-Identifier: MIT
//
//  CanCollector —— CAN 接收线程
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  接口 + 契约 + 桩。start() 恒返回 false，测试一开始是红的。          │
//  │  实现放 src/can/can_collector.cpp。                                │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【职责】
//   一个线程：epoll 等可读 → recvmmsg 批量收 → 逐帧推到 FrameSink。
//   只做「搬运 + 计数」，不解析 DBC、不做业务。解析是下游线程池的事。
//
// 【为什么单独一个线程】
//   * 采集的实时性最高，不能被上游业务阻塞
//   * 绑核到独占 CPU，避免被软中断和用户态线程抢
//   * 出问题只影响这一个线程，其它链路照常
//
// 【背压策略】
//   sink.push() 返回 false 时**不阻塞、不重试**，直接丢弃并计数。
//   原因：CAN 是实时总线，采集线程停下来等下游，只会让内核缓冲区溢出，
//   丢得更多且更不可控。宁可丢在明处（dropped 计数可见）。
//
// 【生命周期】
//   * start() 只能成功一次；已启动时再调返回 false。
//   * stop() 幂等；返回时线程已经 join 完毕。
//   * 析构等价于 stop()。
//   * stop() 的最坏延迟是 epoll_wait 的超时时间（默认 50ms）。
//
// 【线程安全】
//   * start / stop 只能在控制线程调用，不可并发。
//   * stats() 可从任意线程调用。

#pragma once

#include "gateway/can/can_frame.h"
#include "gateway/can/frame_sink.h"
#include "gateway/can/socketcan.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>

namespace gateway::can
{

    class CanCollector
    {
    public:
        struct Options
        {
            int batch = 16;              // 每次 recvmmsg 最多收几帧
            int epoll_timeout_ms = 50;   // 停机检查的最坏延迟
            std::string thread_name = "can-rx";
        };

        struct Stats
        {
            std::uint64_t rx_frames = 0;  // 从内核收到的帧（含被丢弃的）
            std::uint64_t delivered = 0;  // 成功交给 sink 的帧
            std::uint64_t dropped = 0;    // sink 满了丢掉的帧
            std::uint64_t wakeups = 0;    // epoll 返回可读的次数
            std::uint64_t idle_loops = 0; // epoll 超时的次数（可用来判断空转）
        };

        // 注意：不能用 `Options options = Options{}` 做默认实参 ——
        // 嵌套类型的默认成员初始化器在所属类完成之前不可用（error: default
        // member initializer required before the end of its enclosing class）。
        // 所以拆成两个重载。
        CanCollector(SocketCan &can, FrameSink &sink);
        CanCollector(SocketCan &can, FrameSink &sink, Options options);

        ~CanCollector();

        CanCollector(const CanCollector &) = delete;
        CanCollector &operator=(const CanCollector &) = delete;
        CanCollector(CanCollector &&) = delete;
        CanCollector &operator=(CanCollector &&) = delete;

        /// 启动接收线程。can 必须是已打开的状态。
        bool start();

        /// 停止并 join。幂等。
        void stop();

        bool running() const noexcept { return running_.load(std::memory_order_acquire); }

        Stats stats() const noexcept
        {
            Stats result;
            result.rx_frames = rx_frames_.load(std::memory_order_relaxed);
            result.delivered = delivered_.load(std::memory_order_relaxed);
            result.dropped = dropped_.load(std::memory_order_relaxed);
            result.wakeups = wakeups_.load(std::memory_order_relaxed);
            result.idle_loops = idle_loops_.load(std::memory_order_relaxed);
            return result;
        }

    private:
        void run(); // 线程主体

        SocketCan &can_;
        FrameSink &sink_;
        Options options_;

        std::thread thread_;
        std::atomic<bool> running_{false};
        std::atomic<bool> stop_requested_{false};
        std::atomic<bool> started_{false};

        std::atomic<std::uint64_t> rx_frames_{0};
        std::atomic<std::uint64_t> delivered_{0};
        std::atomic<std::uint64_t> dropped_{0};
        std::atomic<std::uint64_t> wakeups_{0};
        std::atomic<std::uint64_t> idle_loops_{0};
        
    };

} // namespace gateway::can