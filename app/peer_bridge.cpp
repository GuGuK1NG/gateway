#include "peer_bridge.h"

#include <chrono>
#include <thread>
#include <utility>
#include <vector>

namespace gateway::app
{

PeerBridge::~PeerBridge()
{
    stop();
}

bool PeerBridge::start(const std::string &bind_addr, std::uint16_t port)
{
    error_.clear();
    if (running_.load(std::memory_order_acquire))
    {
        error_ = "already running";
        return false;
    }
    stopping_.store(false, std::memory_order_relaxed);
    dropped_control_.store(0, std::memory_order_relaxed);

    // 上一轮残留的事件不要带进新一轮（start 时主循环尚未消费）
    {
        core::PeerEvent stale;
        while (queue_.try_pop(stale))
        {
        }
    }

    net::TcpServer::Options options;
    options.framing = net::TcpServer::Options::Framing::Raw;
    options.bind_addr = bind_addr;
    options.port = port;

    tcp_server_ = std::make_unique<net::TcpServer>(options);
    tcp_server_->on_connect([this](net::ConnectionId id)
                            { on_tcp_connect(id); });
    tcp_server_->on_stream([this](net::ConnectionId id, const std::uint8_t *data, std::size_t len)
                           { return on_tcp_stream(id, data, len); });
    tcp_server_->on_close([this](net::ConnectionId id)
                          { on_tcp_close(id); });

    if (!tcp_server_->start())
    {
        error_ = "TcpServer::start failed (bind " + bind_addr + ":" +
                 std::to_string(static_cast<unsigned>(port)) + ")";
        tcp_server_.reset();
        running_.store(false, std::memory_order_release);
        return false;
    }

    running_.store(true, std::memory_order_release);
    return true;
}

void PeerBridge::stop()
{
    stopping_.store(true, std::memory_order_relaxed);
    running_.store(false, std::memory_order_release);
    if (tcp_server_)
    {
        // 停机期 on_close 在调用线程回调；on_tcp_close 见 stopping_ 直接丢弃。
        tcp_server_->stop();
        tcp_server_.reset();
    }
}

std::size_t PeerBridge::drain_events(core::SomeIpGateway &core, std::size_t max_events)
{
    std::size_t count = 0;
    core::PeerEvent event;
    while (count < max_events && queue_.try_pop(event))
    {
        core.handle_peer_event(std::move(event));
        ++count;
    }
    return count;
}

void PeerBridge::pump(core::SomeIpGateway &core)
{
    if (!tcp_server_ || !running_.load(std::memory_order_acquire))
    {
        return;
    }

    // 先发完 outbound，再处理 close（同一 peer 既有待发报文又要关闭时，报文可能来不及发；
    // TCP 已坏时这是允许的）。
    const std::vector<core::Outbound> outbound = core.take_outbound();
    for (const core::Outbound &out : outbound)
    {
        if (base::transport_of(out.peer) != base::TransportKind::Tcp)
        {
            continue;
        }
        const net::ConnectionId conn =
            static_cast<net::ConnectionId>(base::native_of(out.peer));
        tcp_server_->send(conn, out.bytes.data(), out.bytes.size());
        // send 失败不用管：TcpServer 记 dead_fds，随后会走 on_close → Closed → core 清理。
    }

    const std::vector<base::PeerId> closes = core.take_peer_closes();
    for (const base::PeerId peer : closes)
    {
        if (base::transport_of(peer) != base::TransportKind::Tcp)
        {
            continue;
        }
        const net::ConnectionId conn =
            static_cast<net::ConnectionId>(base::native_of(peer));
        tcp_server_->close(conn);
    }
}

bool PeerBridge::enqueue_control(core::PeerEvent event)
{
    // 停机期直接丢弃：此时 core 可能马上销毁，且 stop() 会在调用线程回调 on_close，
    // 若在这里重试到成功会与主线程互相等待（死锁）。
    if (stopping_.load(std::memory_order_relaxed))
    {
        return false;
    }
    if (queue_.try_push(std::move(event)))
    {
        return true;
    }

    // 运行期队列满：有界重试 ≤50ms（try_push 失败不会移动 event，可安全重试）。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (stopping_.load(std::memory_order_relaxed))
        {
            return false;
        }
        if (queue_.try_push(std::move(event)))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void PeerBridge::on_tcp_connect(net::ConnectionId id)
{
    core::PeerEvent event;
    event.kind = core::PeerEvent::Kind::Connected;
    event.peer = base::make_peer_id(base::TransportKind::Tcp, id);

    if (!enqueue_control(std::move(event)))
    {
        // 运行期重试超时：放弃该 peer，关闭连接（core 从不知道它，残留 Data 会被忽略）。
        if (!stopping_.load(std::memory_order_relaxed))
        {
            dropped_control_.fetch_add(1, std::memory_order_relaxed);
            if (tcp_server_)
            {
                tcp_server_->close(id);
            }
        }
    }
}

void PeerBridge::on_tcp_close(net::ConnectionId id)
{
    core::PeerEvent event;
    event.kind = core::PeerEvent::Kind::Closed;
    event.peer = base::make_peer_id(base::TransportKind::Tcp, id);

    // 停机期由 stopping_ 直接丢弃；运行期 50ms 超时也只丢控制事件。
    // 注意：丢失 Closed 时 PeerId 不复用、不会自愈，core 可能保留该 peer 的 Framer/订阅直到重启；
    // 因此计入 dropped_control_events()（正常为 0），在 [stats] 里可见。
    if (!enqueue_control(std::move(event)) &&
        !stopping_.load(std::memory_order_relaxed))
    {
        dropped_control_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool PeerBridge::on_tcp_stream(net::ConnectionId id, const std::uint8_t *data, std::size_t len)
{
    if (stopping_.load(std::memory_order_relaxed))
    {
        return false;
    }
    if (len == 0)
    {
        return true;
    }
    if (data == nullptr)
    {
        return false;
    }

    core::PeerEvent event;
    event.kind = core::PeerEvent::Kind::Data;
    event.peer = base::make_peer_id(base::TransportKind::Tcp, id);
    event.data.assign(data, data + len);

    // 满：返回 false 让 TcpServer 关闭该连接（不静默丢字节）；不再额外 close（避免重复入队）。
    return queue_.try_push(std::move(event));
}

}  // namespace gateway::app
