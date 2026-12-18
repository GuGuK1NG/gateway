// SPDX-License-Identifier: MIT
//
//  CanFrame —— CAN / CAN FD 帧的进程内表示
//
//  刻意做成 POD：可以 memcpy、可以放进无锁队列、不需要虚函数。
//  和内核的 struct can_frame / canfd_frame 是两个东西，读写时要做转换。

#pragma once

#include <cstddef>
#include <cstdint>

namespace gateway::can
{

    inline constexpr std::uint32_t kMaxStandardId = 0x7FFU;      // 11 位
    inline constexpr std::uint32_t kMaxExtendedId = 0x1FFFFFFFU; // 29 位
    inline constexpr std::size_t kMaxDataLen = 64;               // CAN FD 上限

    struct CanFrame
    {
        std::uint32_t id = 0;           // 帧 ID（已去掉标志位，只留纯 ID）
        std::uint64_t timestamp_ns = 0; // 内核收包时刻（CLOCK_REALTIME 的 ns）
        std::uint8_t dlc = 0;           // 数据长度：经典 CAN 0..8，FD 0..64
        bool extended = false;          // 29 位 ID
        bool remote = false;            // 远程帧（RTR）
        bool fd = false;                // CAN FD 帧
        std::uint8_t data[kMaxDataLen] = {};

        /// 这种帧最多能带多少字节
        static constexpr std::size_t max_len(bool is_fd) noexcept
        {
            return is_fd ? kMaxDataLen : 8U;
        }
    };

} // namespace gateway::can
