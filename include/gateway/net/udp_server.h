// SPDX-License-Identifier: MIT
//
//  UdpServer —— IPv4 UDP 传输适配器（M3.2.8）
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  职责：一个 UDP socket 的收发 + endpoint ↔ PeerId 编解码 + 超限检测  │
//  │  不负责：SOME/IP 解码、SD、Peer 表、订阅、close/Connected/Closed   │
//  └───────────────────────────────────────────────────────────────────┘
//
// 【与 TCP 的本质差别（为什么这里没有 ConnectionId）】
//   TCP 是面向连接的：accept 出来的每个连接有 fd / 连接对象 / ConnectionId；
//   TcpServer 的回调用 ConnectionId 表示"是哪条连接"，app 再把
//   ConnectionId 编码成 PeerId（make_peer_id(Tcp, conn_id)）。
//   UDP 没有连接：每条 datagram 自带源 endpoint（IPv4 + port）；
//   UdpServer 不需要保存"每个 peer 一个 fd/连接对象"，回调直接给源 PeerId，
//   send(PeerId) 用 native 里的 endpoint 做 sendto；不需要 close(ConnectionId)。
//   所以 UDP 侧的 native 句柄就是 endpoint_key，PeerId 是自描述的：
//     PeerId = make_peer_id(TransportKind::Udp, endpoint_key)
//     endpoint_key = (uint64_t(ipv4_host_order) << 16) | port
//   （endpoint 辅助函数定义在 udp_server.h，而不是 base/peer_id.h：
//     base 只做"传输无关的句柄编解码"，不包含 IPv4/port 的布局/字节序/系统头。）
//
// 【线程/生命周期】
//   * 单接收线程：start() 起线程；stop() 置停止标志 → join → 关闭 fd；
//     recv 超时由 Options::recv_timeout_ms 控制（默认 50ms，停机最坏延迟同它）。
//   * 回调 on_datagram 在接收线程执行、不在任何锁内；回调方不得阻塞。
//   * send() 可从任意线程调用（sendto 线程安全；只有 fd 一个 socket）。
//   * stats() 可从任意线程调用（快照）。
//   * start() 只能成功一次；成功后再次 start() 返回 false（需 stop() 后重建对象才可重启）。
//     启动阶段失败（bind/socket 等）会清理 fd/epoll，不占用"一次性"；可修正外部条件后重试。
//   * stop() 幂等；返回时接收线程已 join、fd 已关闭；未 start 的对象调用 stop()/析构安全。
//   * on_datagram 必须在 start() 前设置；start() 成功后不再允许更换 handler（未设置则 start 返回 false）。
//
// 【超限/截断】
//   max_datagram_size 是本类 Options（默认 1400），指 datagram 总长（含 SOME/IP 16B 头）。
//   接收缓冲 = max_datagram_size；recvmsg(..., 0) 之后检查 msg_flags & MSG_TRUNC：
//     - 截断 / 超过 max → 丢弃、oversize_dropped++，不回调；
//     - 不做 IP 分片重组；调用方要保证发送方不依赖超大 UDP 报文（SOME/IP-TP 不在本步）。
//   core 不感知 max_datagram_size；回调出去的一定是未截断、size <= max 的 datagram。
//
// 【边界（不要在 UdpServer 里做的事）】
//   * 不 decode_message / 不判断 SD / 不维护 udp_peers_ / 不订阅 / 不生成 outbound；
//   * 不做 Connected/Closed/close；UDP 生命周期由 core（首包隐式建 Peer）与 M3.2.9 TTL 管；
//   * 不绑定 SD 30490/组播（M3.2.9）；不做重传/乱序/去重（UDP 语义）；
//   * 不 include core/ 或 someip/；只依赖 base + OS socket/线程。
//
// 【PeerId 辅助（endpoint 编解码）】
//   见本文件底部的 make_udp_peer_id / udp_endpoint_of；
//   ipv4_host_order 是主机序（inet_pton/inet_addr 的网络序再 ntohl）；反向用 htonl/htons。
//
// 【测试（M3.2.8 A60）】
//   tests/test_udp_server.cpp：loopback 收发、PeerId 编解码、单 datagram 单回调、
//   16B 空 payload 合法、超 max/截断 → oversize_dropped、send 失败/未知 PeerId、
//   stop 幂等、未 start 安全、stats、多客户端；不依赖 vcan。

#pragma once

#include "gateway/base/peer_id.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace gateway::net
{

/// 把 IPv4（主机序）与 port 打包成 UDP PeerId 的 native key。
/// 公式：endpoint_key = (uint64_t(ipv4_host_order) << 16) | port；
/// 注意：先把 ipv4 转 uint64_t 再左移 16（32 位移位会丢高位）。
base::PeerId make_udp_peer_id(std::uint32_t ipv4_host_order, std::uint16_t port) noexcept;

/// 从 UDP PeerId 反解 endpoint；非 Udp PeerId / invalid 返回 false。
/// ipv4_host_order 输出为主机序（供 sockaddr_in 用 htonl/htons 转网络序）。
bool udp_endpoint_of(base::PeerId peer, std::uint32_t &ipv4_host_order,
                     std::uint16_t &port) noexcept;

class UdpServer
{
public:
    struct Options
    {
        std::string bind_addr = "0.0.0.0";
        std::uint16_t port = 0;                 // 0 = 内核分配（port() 可回读实际端口）
        std::size_t max_datagram_size = 1400;   // datagram 总长上限（含 16B SOME/IP 头）
        std::uint32_t recv_timeout_ms = 50;     // 停机/超时轮询粒度（>0）
    };

    /// socket 级统计（不含 SOME/IP 语义；Peers/订阅在 core）。
    /// 命名与 M3.2.8 文档/capture 一致：rx_datagrams / tx_datagrams / rx_errors / oversize_dropped。
    struct Stats
    {
        std::uint64_t rx_datagrams = 0;    // 从内核收到并交给 handler 的 datagram 数
        std::uint64_t rx_errors = 0;       // recvmsg/read 的真实错误（不含 EAGAIN/EINTR）
        std::uint64_t tx_datagrams = 0;    // sendto 成功的 datagram 数
        std::uint64_t oversize_dropped = 0; // 超 max_datagram_size 或 MSG_TRUNC 截断被丢弃的数
    };

    /// 回调签名：源 endpoint 的 PeerId + datagram 字节。
    /// PeerId = make_peer_id(TransportKind::Udp, endpoint_key)；
    /// data 只在回调期间有效；回调在接收线程、锁外执行，不能阻塞。
    using DatagramHandler =
        std::function<void(base::PeerId peer, const std::uint8_t *data, std::size_t len)>;

    explicit UdpServer(Options options);
    ~UdpServer();

    UdpServer(const UdpServer &) = delete;
    UdpServer &operator=(const UdpServer &) = delete;
    UdpServer(UdpServer &&) = delete;
    UdpServer &operator=(UdpServer &&) = delete;

    /// 启动：校验 Options → socket/bind → epoll/poll → 起接收线程。
    /// 要求 on_datagram 已设置；Options.max_datagram_size >= 16、recv_timeout_ms > 0。
    /// 失败返回 false（error() 给原因），清理 fd/epoll 后可重试；成功后只能 stop（再 start 返回 false）。
    bool start();

    /// 幂等；置停止标志 → join 接收线程 → 关闭 fd/epoll；返回时回调不会再执行。
    /// 未 start 的对象调用也安全；析构等价 stop()。
    void stop();

    /// 向某个 UDP endpoint 发送原始 datagram（不解析、不加前缀）。
    /// 要求 peer 是 Udp PeerId（否则 false）；data == nullptr 且 len > 0 → false；
    /// len == 0 视为非法数据面报文 → false（SOME/IP 至少 16B；如需空 UDP 报文另行扩展）。
    /// 可在任意线程调用（sendto 线程安全）；失败返回 false，不重试、不缓存；
    /// 发送失败不增加 rx_errors；需要观测时由 app/PeerBridge 计数（或后续加 tx_errors）。
    /// UDP 丢包由上层语义接受；不重传。
    bool send(base::PeerId peer, const std::uint8_t *data, std::size_t len);

    /// 设置 datagram 回调；必须在 start() 前调用。start() 成功后不得更换。
    /// 回调里只应做"复制/入队"（app 用 try_push，满则丢包计数），不能碰 core、不能阻塞。
    void on_datagram(DatagramHandler handler);

    /// start() 失败原因（空串表示最近一次 start 成功/尚未失败）；控制线程读取。
    const std::string &error() const noexcept { return error_; }

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    /// 实际绑定端口（Options::port==0 时由内核分配；start 成功后可读）。
    std::uint16_t port() const noexcept { return port_.load(std::memory_order_acquire); }

    /// 线程安全快照（接收线程/主线程均可调用）。
    Stats stats() const;

    void io_loop();

private:
    std::atomic<bool> running_{false};

    // started_ 只在 start 成功后置 true；失败不占用启动机会；成功后再次 start 返回 false。
    std::atomic<bool> started_{false};

    std::atomic<std::uint16_t> port_{0};
    std::thread thread_;
    Options options_;

    // 接收线程/发送线程/主线程都可能更新或读取；逐字段 atomic，stats() 做快照。
    std::atomic<std::uint64_t> rx_datagrams_{0};
    std::atomic<std::uint64_t> rx_errors_{0};
    std::atomic<std::uint64_t> tx_datagrams_{0};
    std::atomic<std::uint64_t> oversize_dropped_{0};

    DatagramHandler on_datagram_;
    std::string error_;

    // Impl 只应有 socket fd / epoll(or poll) fd / stop_requested；不要放 Conn、by_fd、peer_to_fd！
    // UDP 没有 per-connection 状态：endpoint 就在 PeerId 的 native 里，send(peer) 解出 sockaddr 即可。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace gateway::net
