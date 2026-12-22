#include "can_source.h"
#include <chrono>
#include <cstdint>
#include <thread>

namespace gateway::can
{
    void CanSource::run_simulator(gateway::can::SocketCan &tx, unsigned period_ms)
    {
        using clock = std::chrono::steady_clock;

        std::uint32_t tick = 0;
        auto next = clock::now();

        while (!sim_stop_.load(std::memory_order_relaxed))
        {
            // ---- 帧 1000: EngineData ----
            // EngineSpeed : 0|16@1+ (0.25,0)   → raw 0..6000 循环
            // CoolantTemp : 16|8@1- (1,-40)    → raw -20..100 循环（有符号）
            gateway::can::CanFrame engine;
            engine.id = 1000;
            engine.dlc = 8;

            const std::uint32_t speed_raw = (tick * 50) % 6000; // 0..5950
            engine.data[0] = static_cast<std::uint8_t>(speed_raw & 0xFF);
            engine.data[1] = static_cast<std::uint8_t>((speed_raw >> 8) & 0xFF);
            // Intel 8 位有符号：直接放补码
            const int temp_raw = static_cast<int>(tick % 120) - 20; // -20..99
            engine.data[2] = static_cast<std::uint8_t>(static_cast<std::int8_t>(temp_raw));
            tx.send(engine);

            // ---- 帧 1024: VehicleSpeed ----
            // WheelSpeed : 7|16@0+ (0.01,0)  → Motorola！高字节在 byte0
            // BrakeActive: 20|1@1+           → bit20 = byte2 的 bit4
            gateway::can::CanFrame vehicle;
            vehicle.id = 1024;
            vehicle.dlc = 8;

            const std::uint32_t wheel_raw = (tick * 20) % 25000;                          // 0..24980 → 0..249.8 km/h
            vehicle.data[0] = static_cast<std::uint8_t>((wheel_raw >> 8) & 0xFF);         // 高字节
            vehicle.data[1] = static_cast<std::uint8_t>(wheel_raw & 0xFF);                // 低字节
            vehicle.data[2] = static_cast<std::uint8_t>((tick % 100 < 20) ? 0x10 : 0x00); // brake
            tx.send(vehicle);

            ++tick;

            next += std::chrono::milliseconds(period_ms);
            std::this_thread::sleep_until(next);
        }
    }
    bool CanSource::start(const std::string &iface,
                          bool simulate,
                          unsigned period_ms)
    {
        error_.clear();
        if (running_)
        {
            error_ = "already running";
            return false;
        }
        if (simulate && period_ms == 0)
        {
            error_ = "period_ms must be > 0";
            return false;
        }

        // 上一次运行残留在队列里的帧不要带进新一轮（start 时主循环尚未消费）
        {
            can::CanFrame stale;
            while (queue_.try_pop(stale))
            {
            }
        }
        last_stats_ = {};

        rx_ = std::make_unique<SocketCan>(iface);
        if (!rx_->is_open())
        {
            error_ = "failed to open CAN interface " + iface + ": " + rx_->reason();
            rx_.reset();
            return false;
        }
        if (simulate)
        {
            tx_ = std::make_unique<SocketCan>(iface);
            if (!tx_->is_open())
            {
                error_ = "failed to open CAN interface " + iface + " for simulation: " + tx_->reason();
                tx_.reset();
                rx_.reset();
                return false;
            }
            tx_->set_recv_own(false);
        }
        collector_ = std::make_unique<CanCollector>(*rx_, sink_);
        if (!collector_->start())
        {
            // 先拆 collector（它持有 rx_ 的引用），再关 socket
            collector_.reset();
            rx_.reset();
            tx_.reset();
            error_ = "failed to start collector";
            return false;
        }
        if (simulate)
        {
            sim_stop_.store(false, std::memory_order_relaxed);
            simulator_ = std::thread([this, period_ms]
                                     { run_simulator(*tx_, period_ms); });
        }
        running_ = true;
        return true;
    }
    void CanSource::stop()
    {
        sim_stop_.store(true, std::memory_order_relaxed);
        if (simulator_.joinable())
        {
            simulator_.join();
        }
        if (collector_)
        {
            last_stats_ = collector_->stats();
            collector_->stop();
            collector_.reset();
        }
        rx_.reset();
        tx_.reset();
        running_ = false;
    }
    
    can::CanCollector::Stats CanSource::collector_stats() const noexcept{
        if (collector_)
        {
            return collector_->stats();
        }
        return last_stats_;
    }
    const std::string& CanSource::error() const noexcept{
        return error_;
    }
    size_t CanSource::queue_size() const noexcept{
        return queue_.size();
    }
    CanSource::~CanSource()
    {
        stop();
    }
}

