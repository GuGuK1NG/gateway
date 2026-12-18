// SPDX-License-Identifier: MIT
//
//  FrameSink —— 采集线程要把帧推到哪里
//
//  为什么抽象成接口而不是直接塞一个队列模板参数：
//    * CanCollector 保持非模板 → 实现可以放 .cpp，改实现不重编调用方
//    * 测试里可以注入「必定失败」的 sink 来验证背压行为
//    * 以后换成 MPMC、加多播、加过滤，都不用改采集器
//
//  一次虚调用约 2ns，相对 recvmmsg 的系统调用成本可以忽略。

#pragma once

#include "gateway/base/spsc_queue.h"
#include "gateway/can/can_frame.h"

#include <cstddef>

namespace gateway::can
{

    class FrameSink
    {
    public:
        virtual ~FrameSink() = default;

        /// 非阻塞投递。返回 false 表示这一帧被丢弃（通常是队列满）。
        ///
        /// 契约：
        ///   * 实现**不允许**阻塞，采集线程不能被下游拖住。
        ///   * 返回 false 不算错误，调用方只负责计数。
        virtual bool push(const CanFrame &frame) = 0;
    };

    /// 把一个 SpscQueue 包装成 FrameSink
    template <std::size_t Capacity>
    class SpscQueueSink final : public FrameSink
    {
    public:
        explicit SpscQueueSink(base::SpscQueue<CanFrame, Capacity> &queue) noexcept
            : queue_(queue) {}

        bool push(const CanFrame &frame) override { return queue_.try_push(frame); }

        base::SpscQueue<CanFrame, Capacity> &queue() noexcept { return queue_; }

    private:
        base::SpscQueue<CanFrame, Capacity> &queue_;
    };

} // namespace gateway::can