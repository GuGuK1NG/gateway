// SPDX-License-Identifier: MIT
//
//  SocketCan —— 一个 CAN 接口的 RAII 封装（PF_CAN / SOCK_RAW）
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  接口 + 契约 + 桩。桩让 is_open() 恒为 false，测试一开始是红的。     │
//  │  实现放 src/can/socketcan.cpp（非模板类，必须 .h/.cpp 分离）。       │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【契约】
//   * 构造失败不抛异常：fd_ 置 -1，is_open() 返回 false，reason() 给原因。
//   * receive() 非阻塞：没有帧就返回 0；真正的错误计入 stats().rx_errors。
//   * receive() 只在**一个线程**里调用；send() 可从多个线程调用（内核自己串行化）。
//   * 析构自动 close(fd)，可重复调用 close()。
//
// 【失败语义】
//   * send() 返回 false：内核发送队列满（ENOBUFS）或接口不可用。
//   * set_xxx() 返回 false：内核不支持该选项（例如 vcan 不支持 FD）。
//
// 【入门必读】
//   CAN 总线至少要两个节点，单节点发送会一路 ACK Error 直到 bus-off。
//   所以收之前得有人发——见 scripts/setup_vcan.sh 和测试里的写法。

#pragma once

#include "gateway/can/can_frame.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gateway::can
{

    class SocketCan
    {
    public:
        struct Stats
        {
            std::uint64_t rx_frames = 0;  // 收到的数据帧
            std::uint64_t tx_frames = 0;  // 成功发出的帧
            std::uint64_t rx_errors = 0;  // 收到的错误帧
            std::uint64_t tx_dropped = 0; // 发不出去（队列满）的次数
        };

        /// 打开并绑定一个 CAN 接口，如 "can0" / "vcan0"。
        explicit SocketCan(const std::string &ifname);

        ~SocketCan();

        SocketCan(const SocketCan &) = delete;
        SocketCan &operator=(const SocketCan &) = delete;
        SocketCan(SocketCan &&) = delete;
        SocketCan &operator=(SocketCan &&) = delete;

        bool is_open() const noexcept { return fd_ >= 0; }
        int fd() const noexcept { return fd_; }
        unsigned ifindex() const noexcept { return ifindex_; }
        const std::string &reason() const noexcept { return reason_; }

        /// 只接收这些 ID（多个 ID 之间是「或」）。空列表 = 全收。
        bool set_filters(const std::vector<std::uint32_t> &ids, bool extended = false);

        /// 自己发的帧要不要回环进**本机接收路径**（默认开）。
        /// 关掉之后，本机任何 socket 都收不到你发的帧——包括别的线程的接收端。
        bool set_loopback(bool on);

        /// **发送方 socket 自己**要不要收到自己发的帧（默认关）。
        /// 注意和 set_loopback 的区别：这是 socket 级的，那个是整条接收路径级的。
        bool set_recv_own(bool on);

        /// 是否接收错误帧（CAN_ERR_*）。打开后才能统计 bus-off 之类。
        bool set_error_frames(bool on);

        /// 是否允许 CAN FD 帧（需要驱动和内核支持）。
        bool set_fd_frames(bool on);

        /// 是否让内核给收到的帧打时间戳（SO_TIMESTAMPNS）。
        bool set_timestamps(bool on);

        /// 非阻塞批量收帧。返回实际收到的帧数（0 = 当前没数据）。
        std::size_t receive(CanFrame *out, std::size_t max_frames);

        /// 发一帧。
        bool send(const CanFrame &frame);

        Stats stats() const noexcept { return stats_; }

    private:
        void close() noexcept;

        std::string ifname_;
        std::string reason_;
        int fd_ = -1;
        unsigned ifindex_ = 0;
        bool timestamps_ = false;
        Stats stats_{};
    };

} // namespace gateway::can
