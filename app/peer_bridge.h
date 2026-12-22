#pragma once

#include "gateway/base/mpmc_queue.h"
#include "gateway/core/someip_gateway.h"
#include "gateway/net/tcp_server.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace gateway::app
{

/// TCP 传输适配器：TcpServer Raw 回调 ↔ core 的 PeerEvent / Outbound。
///
/// 线程模型（§2.3 / §2.8）：
///   * TcpServer 三个 Raw 回调跑在 IO 线程（停机期 on_close 在调用 stop() 的线程）；
///     回调里只做"构造 PeerEvent + 入队/有界重试"，不碰 core。
///   * drain_events()/pump() 由主循环（单线程）调用。
///   * on_close 的运行期/停机期线程不固定，所以任何回调都不能假设自己所在线程。
///
/// 队列满策略：
///   * Data：try_push 失败 → on_stream 返回 false（TcpServer 关连接，不静默丢字节）；
///   * Connected/Closed：运行期有界重试 ≤50ms；stopping_ 期间直接丢弃（防 stop() 死锁）；
///   * Connected 重试超时 → 关闭该连接（放弃该 peer）。
///
/// PeerId 编码：PeerId = base::make_peer_id(TransportKind::Tcp, ConnectionId)；
/// 路由时用 transport_of/native_of 反解。
class PeerBridge
{
public:
    static constexpr std::size_t kQueueCapacity = 4096;

    PeerBridge() = default;
    ~PeerBridge();

    PeerBridge(const PeerBridge &) = delete;
    PeerBridge &operator=(const PeerBridge &) = delete;
    PeerBridge(PeerBridge &&) = delete;
    PeerBridge &operator=(PeerBridge &&) = delete;

    /// 建 TcpServer（Raw 模式）并启动监听。失败返回 false；error() 给原因。
    /// 运行中重复调用返回 false。
    bool start(const std::string &bind_addr, std::uint16_t port);

    /// 置 stopping → 停 TcpServer（join IO 线程，停机期 on_close 被丢弃）→ 释放 server。
    /// 幂等；可在未 start / start 失败的对象上安全调用。
    void stop();

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }
    const std::string &error() const noexcept { return error_; }

    /// 运行期 Connected/Closed 有界重试 50ms 仍失败而被丢弃的控制事件数。
    /// 正常应为 0；若 >0，极少数情况下 core 可能残留已断开 peer 的 Framer/订阅直到重启。
    std::uint64_t dropped_control_events() const noexcept
    {
        return dropped_control_.load(std::memory_order_relaxed);
    }

    /// 主循环消费：把最多 max_events 条 PeerEvent 交给 core（默认 256）。
    /// 返回实际处理条数。
    std::size_t drain_events(core::SomeIpGateway &core, std::size_t max_events = 256);

    /// 主循环出口：先发 core.take_outbound()，再按 core.take_peer_closes() 关 peer。
    /// 仅路由 TCP peer（transport_of == Tcp，native_of 反解 ConnectionId）；其它传输忽略。
    void pump(core::SomeIpGateway &core);

private:
    /// 入队一条控制事件（Connected/Closed）；失败时有界重试 ≤50ms。
    /// stopping_ 期间立即返回 false。try_push 失败不移动 event，可安全重试。
    bool enqueue_control(core::PeerEvent event);

    void on_tcp_connect(net::ConnectionId id);
    void on_tcp_close(net::ConnectionId id);
    bool on_tcp_stream(net::ConnectionId id, const std::uint8_t *data, std::size_t len);

    std::unique_ptr<net::TcpServer> tcp_server_;
    base::MpmcQueue<core::PeerEvent, kQueueCapacity> queue_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<std::uint64_t> dropped_control_{0};
    std::string error_;
};

}  // namespace gateway::app
