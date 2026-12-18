// SPDX-License-Identifier: MIT
//
//  SocketCan 实现
//
//  非模板类，所以实现放 .cpp —— 改实现不用重编所有包含头文件的文件。
//
//  三个容易混的 socket 选项（见 M2.1_SocketCan讲解.md §3）：
//    CAN_RAW_LOOPBACK     ：这一路 socket 发出的帧，要不要回环进本机接收路径
//    CAN_RAW_RECV_OWN_MSGS：发送方 socket 自己要不要收到自己发的帧
//  两者是「与」的关系：LOOPBACK=0 时谁都收不到；LOOPBACK=1 且 RECV_OWN=1 时发送方自己也收。

#include "gateway/can/socketcan.h"

#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace gateway::can
{

    namespace
    {
        // 一次 recvmmsg 最多收多少帧。太大吃栈，太小 syscall 次数多。
        constexpr int kBatchMax = 16;
    }

    SocketCan::SocketCan(const std::string &ifname)
        : ifname_(ifname)
    {
        fd_ = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
        if (fd_ < 0)
        {
            reason_ = std::string("socket: ") + std::strerror(errno);
            return;
        }

        ifindex_ = ::if_nametoindex(ifname_.c_str());
        if (ifindex_ == 0)
        {
            reason_ = "接口不存在: " + ifname_;
            ::close(fd_);
            fd_ = -1;
            return;
        }

        struct sockaddr_can addr{};
        addr.can_family = AF_CAN;
        addr.can_ifindex = static_cast<int>(ifindex_);
        if (::bind(fd_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0)
        {
            reason_ = std::string("bind: ") + std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            return;
        }

        // 非阻塞：receive() 的契约是「没帧就返回 0」
        const int flags = ::fcntl(fd_, F_GETFL, 0);
        if (flags >= 0)
        {
            (void)::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        }
    }

    SocketCan::~SocketCan()
    {
        close();
    }

    void SocketCan::close() noexcept
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool SocketCan::set_filters(const std::vector<std::uint32_t> &ids, bool extended)
    {
        if (fd_ < 0)
        {
            return false;
        }

        std::vector<can_filter> filters;
        filters.reserve(ids.size());
        const canid_t mask = extended ? CAN_EFF_MASK : CAN_SFF_MASK;
        for (std::uint32_t id : ids)
        {
            filters.push_back(can_filter{id, mask});
        }

        // 空列表 + 长度 0 = 接收所有帧（内核约定）
        const void *data = filters.empty() ? nullptr : static_cast<const void *>(filters.data());
        const socklen_t len = static_cast<socklen_t>(filters.size() * sizeof(can_filter));
        return ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_FILTER, data, len) == 0;
    }

    bool SocketCan::set_loopback(bool on)
    {
        // 内核要求 int，不是 bool —— sizeof(bool) 是 1，传 &on 会被 EINVAL 拒绝
        const int value = on ? 1 : 0;
        return ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_LOOPBACK, &value, sizeof(value)) == 0;
    }

    bool SocketCan::set_recv_own(bool on)
    {
        const int value = on ? 1 : 0;
        return ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &value, sizeof(value)) == 0;
    }

    bool SocketCan::set_error_frames(bool on)
    {
        // mask 为 0 表示一个错误帧都不要
        const can_err_mask_t mask = on ? CAN_ERR_MASK : 0;
        return ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &mask, sizeof(mask)) == 0;
    }

    bool SocketCan::set_fd_frames(bool on)
    {
        const int value = on ? 1 : 0;
        return ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &value, sizeof(value)) == 0;
    }

    bool SocketCan::set_timestamps(bool on)
    {
        const int value = on ? 1 : 0;
        if (::setsockopt(fd_, SOL_SOCKET, SO_TIMESTAMPNS, &value, sizeof(value)) != 0)
        {
            return false;
        }
        timestamps_ = on;
        return true;
    }

    std::size_t SocketCan::receive(CanFrame *out, std::size_t max_frames)
    {
        if (fd_ < 0 || out == nullptr || max_frames == 0)
        {
            return 0;
        }

        const std::size_t batch = std::min<std::size_t>(max_frames, kBatchMax);

        // 用 canfd_frame 当容器：它是超集（72 字节），经典帧（16 字节）也能装。
        struct canfd_frame raw[kBatchMax]{};
        struct iovec iov[kBatchMax];
        struct mmsghdr msgs[kBatchMax]{};

        // ---- 阶段一：准备请求 ----
        for (std::size_t i = 0; i < batch; ++i)
        {
            iov[i].iov_base = &raw[i];
            iov[i].iov_len = sizeof(struct canfd_frame);
            msgs[i].msg_hdr.msg_iov = &iov[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        // ---- 阶段二：一次性收 ----
        const int n = ::recvmmsg(fd_, msgs, static_cast<unsigned int>(batch), MSG_DONTWAIT, nullptr);
        if (n <= 0)
        {
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            {
                ++stats_.rx_errors;
            }
            return 0;
        }

        // ---- 阶段三：处理结果（现在 msg_len 才有意义）----
        std::size_t delivered = 0;
        for (int i = 0; i < n; ++i)
        {
            const struct canfd_frame *f = &raw[i];
            const canid_t cid = f->can_id;

            // 错误帧不进数据路径，只计数
            if ((cid & CAN_ERR_FLAG) != 0)
            {
                ++stats_.rx_errors;
                continue;
            }

            CanFrame &dst = out[delivered];
            dst.extended = (cid & CAN_EFF_FLAG) != 0;
            dst.remote = (cid & CAN_RTR_FLAG) != 0;
            dst.fd = (msgs[i].msg_len == CANFD_MTU);
            dst.id = cid & (dst.extended ? CAN_EFF_MASK : CAN_SFF_MASK);
            dst.dlc = f->len;
            if (dst.dlc > kMaxDataLen)
            {
                dst.dlc = static_cast<std::uint8_t>(kMaxDataLen);
            }
            std::memcpy(dst.data, f->data, dst.dlc);
            dst.timestamp_ns = 0; // TODO: 解析 CMSG 的 SO_TIMESTAMPNS
            ++delivered;
        }

        stats_.rx_frames += delivered;
        return delivered;
    }

    bool SocketCan::send(const CanFrame &frame)
    {
        if (fd_ < 0)
        {
            return false;
        }

        struct canfd_frame f{};
        f.can_id = (frame.id & (frame.extended ? CAN_EFF_MASK : CAN_SFF_MASK)) |
                   (frame.extended ? CAN_EFF_FLAG : 0) |
                   (frame.remote ? CAN_RTR_FLAG : 0);

        std::size_t len = 0;
        if (frame.fd)
        {
            f.len = frame.dlc;
            std::memcpy(f.data, frame.data, std::min<std::size_t>(frame.dlc, kMaxDataLen));
            len = sizeof(struct canfd_frame); // 72 字节 → 内核按 FD 帧解析
        }
        else
        {
            const auto dlc = static_cast<std::uint8_t>(std::min<unsigned int>(frame.dlc, 8U));
            f.len = dlc;
            std::memcpy(f.data, frame.data, dlc);
            len = sizeof(struct can_frame); // 16 字节 → 内核按经典帧解析
        }

        const ssize_t written = ::write(fd_, &f, len);
        if (written < 0 || static_cast<std::size_t>(written) != len)
        {
            ++stats_.tx_dropped; // 发送队列满或其他错误
            return false;
        }

        ++stats_.tx_frames;
        return true;
    }

} // namespace gateway::can
