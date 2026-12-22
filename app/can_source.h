#pragma once
#include "gateway/can/socketcan.h"
#include "gateway/can/can_collector.h"
#include "gateway/can/frame_sink.h"
#include "gateway/base/spsc_queue.h"
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>

namespace gateway::can
{
class CanSource
{
public:
    CanSource() = default;
    ~CanSource();
    static constexpr size_t kQueueCapacity = 1024;

    /// 启动 CAN 源：打开接口 → 启采集线程 → （可选）启模拟器线程。
    /// 失败返回 false；error() 给出原因。运行中重复调用返回 false。
    bool start(const std::string &iface,
               bool simulate = false,
               unsigned period_ms = 10);
    /// 幂等；返回时模拟器/采集线程均已 join、socket 已关闭。
    void stop();
    bool running() const noexcept { return running_; }

    /// 主循环消费 CAN 帧（仅一个消费者）。
    bool try_pop(can::CanFrame &out) { return queue_.try_pop(out); }

    can::CanCollector::Stats collector_stats() const noexcept;
    const std::string &error() const noexcept;
    size_t queue_size() const noexcept;

private:
    void run_simulator(can::SocketCan &tx, unsigned period_ms); // 模拟器线程调
    base::SpscQueue<can::CanFrame, kQueueCapacity> queue_;
    can::SpscQueueSink<kQueueCapacity> sink_{queue_}; // 引用 queue_
    std::unique_ptr<can::SocketCan> rx_;              // 给 collector 读
    std::unique_ptr<can::SocketCan> tx_;              // 仅 simulate：给模拟器写
    std::unique_ptr<can::CanCollector> collector_;    // 引用 *rx_ 和 sink_
    std::thread simulator_;
    std::atomic<bool> sim_stop_{false};
    bool running_ = false;
    std::string error_;
    can::CanCollector::Stats last_stats_{}; // stop() 后仍可查询最终统计
};
}