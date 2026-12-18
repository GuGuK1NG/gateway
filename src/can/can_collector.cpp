// SPDX-License-Identifier: MIT
//
//  CanCollector 实现（桩）
//
//  实现步骤见 M2.2_采集管线讲解.md §2：
//    1. epoll_create1(0)
//    2. epoll_ctl(ADD, can.fd(), EPOLLIN)
//    3. 循环：epoll_wait(timeout) → 可读就 can.receive(buf, batch)
//    4. 每一帧 sink.push()，失败则 ++dropped
//    5. stop_requested_ 为真就退出
//    6. 退出前 epoll_close / close(epfd)

#include "gateway/can/can_collector.h"

#include <utility>
#include <thread>
#include <sys/epoll.h>
#include <chrono>
#include <unistd.h>

namespace gateway::can
{

    CanCollector::CanCollector(SocketCan &can, FrameSink &sink)
        : CanCollector(can, sink, Options{})
    {
    }

    CanCollector::CanCollector(SocketCan &can, FrameSink &sink, Options options)
        : can_(can), sink_(sink), options_(std::move(options))
    {
    }

    CanCollector::~CanCollector()
    {
        stop();
    }

    bool CanCollector::start()
    {
        // TODO(you): 检查 can_.is_open()，起线程，置 running_
        if (!can_.is_open())
        {
            return false;
        }
        if (started_.exchange(true))
        {
            return false;
        }
        running_.exchange(true);
        thread_ = std::thread([this]
                              { run(); });

        return true;
    }

    void CanCollector::stop()
    {
        // TODO(you): 置 stop_requested_，join，复位状态
        stop_requested_.store(true);
        if (thread_.joinable())
        {
            thread_.join();
        }
        running_.store(false);
    }

    void CanCollector::run()
    {
        const int epoll_fd = ::epoll_create1(0);
        if (epoll_fd < 0)
        {
            return;
        }
        struct epoll_event ev{};
        ev.events = EPOLLIN;
        // data 是内核原样回传的用户数据，填成被监听的 fd 才方便排查
        ev.data.fd = can_.fd();
        if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, can_.fd(), &ev) < 0)
        {
            ::close(epoll_fd);
            return;
        }

        CanFrame buffer[32];
        int batch = options_.batch > 0 ? options_.batch : 16;
        if (batch > 32)
        {
            batch = 32;
        }

        while (!stop_requested_.load(std::memory_order_relaxed))
        {
            struct epoll_event out{};
            const int n = ::epoll_wait(epoll_fd, &out, 1, options_.epoll_timeout_ms);

            if (n == 0)
            {
                idle_loops_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue; // 被信号打断，重来
                }
                break; // 真错误
            }

            wakeups_.fetch_add(1, std::memory_order_relaxed);

            for (;;)
            {
                const std::size_t got = can_.receive(buffer, static_cast<std::size_t>(batch));
                if (got == 0)
                    break;

                for (std::size_t i = 0; i < got; ++i)
                {
                    rx_frames_.fetch_add(1, std::memory_order_relaxed);
                    if (sink_.push(buffer[i]))
                    {
                        delivered_.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        dropped_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        ::close(epoll_fd);
    }

} // namespace gateway::can