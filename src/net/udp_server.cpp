#include "gateway/net/udp_server.h"
#include <cerrno>
#include <atomic>
#include <cstdint>
#include <thread>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
namespace gateway::net
{
    namespace
    {
        constexpr int kMaxEvents = 64;
    }

    base::PeerId make_udp_peer_id(std::uint32_t ipv4_host_order, std::uint16_t port) noexcept
    {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(ipv4_host_order) << 16) | port;
        return base::make_peer_id(base::TransportKind::Udp, key);
    }

    bool udp_endpoint_of(base::PeerId peer, std::uint32_t &ipv4_host_order,
                         std::uint16_t &port) noexcept
    {
        if (base::transport_of(peer) != base::TransportKind::Udp)
        {
            return false;
        }
        const std::uint64_t key = base::native_of(peer);
        // key 只用低 48 位：高 8 位必须为 0；port=0 不是合法目标 endpoint
        if ((key >> 48) != 0)
        {
            return false;
        }
        const std::uint16_t p = static_cast<std::uint16_t>(key & 0xFFFFu);
        if (p == 0)
        {
            return false;
        }
        ipv4_host_order = static_cast<std::uint32_t>((key >> 16) & 0xFFFFFFFFu);
        port = p;
        return true;
    }

    struct UdpServer::Impl{

       int fd=-1;
       int epoll_fd=-1;
       std::atomic<bool> stop_requested{false};
       // send() 与 stop() 可能并发：用锁保护 fd 的生命周期（close 等待在途 sendto）
       mutable std::mutex fd_mu;

    };
    UdpServer::UdpServer(Options options)
        : options_(std::move(options)), impl_(std::make_unique<Impl>()) {}

    UdpServer::~UdpServer()
    {
        stop();
    }
    bool UdpServer::start()
    {
        if (started_.load(std::memory_order_acquire))
        {
            error_ = "already started";
            return false;
        }
        error_.clear();
        if(!on_datagram_)
        {
            error_ = "on_datagram_ is not set";
            return false;
        }
        if(options_.max_datagram_size < 16)
        {
            error_ = "max_datagram_size must be >= 16";
            return false;
        }
        if(options_.recv_timeout_ms == 0){
            error_ = "recv_timeout_ms must be > 0";
            return false;
        }

        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0)
        {
            error_ = "socket failed";
            return false;
        }
        int epoll_fd = -1;
        auto fail = [&](const char *what) {
            error_ = what;
            port_.store(0, std::memory_order_release);
            if (epoll_fd >= 0)
            {
                ::close(epoll_fd);
                epoll_fd = -1;
            }
            if (fd >= 0)
            {
                ::close(fd);
                fd = -1;
            }
            return false;
        };

        int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(options_.port);
        if (::inet_pton(AF_INET, options_.bind_addr.c_str(), &addr.sin_addr) != 1){
            return fail("inet_pton failed");
        }
        if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
        {
            return fail("bind failed");
        }
        sockaddr_in actual_addr{};
        socklen_t len = sizeof(actual_addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&actual_addr), &len) != 0)
        {
            return fail("getsockname failed");
        }
        const std::uint16_t actual_port = ntohs(actual_addr.sin_port);
        options_.port = actual_port;
        port_.store(actual_port, std::memory_order_release);

        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        {
            return fail("fcntl failed");
        }

        epoll_fd = ::epoll_create1(0);
        if (epoll_fd < 0)
        {
            return fail("epoll_create1 failed");
        }
        epoll_event ev{};
        ev.events = EPOLLIN; // 水平触发：每次事件读一个 datagram，socket 仍有数据会再次唤醒
        ev.data.fd = fd;
        if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0)
        {
            return fail("epoll_ctl failed");
        }

        impl_->fd = fd;
        impl_->epoll_fd = epoll_fd;
        impl_->stop_requested.store(false, std::memory_order_relaxed);
        started_.store(true, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        try
        {
            thread_ = std::thread([this](){ io_loop(); });
        }
        catch (...)
        {
            running_.store(false, std::memory_order_release);
            started_.store(false, std::memory_order_release);
            impl_->fd = -1;
            impl_->epoll_fd = -1;
            port_.store(0, std::memory_order_release);
            ::close(epoll_fd);
            ::close(fd);
            error_ = "thread create failed";
            return false;
        }
        return true;
    }
    void UdpServer::io_loop(){
        epoll_event events[kMaxEvents];
        std::vector<std::uint8_t> buffer(options_.max_datagram_size);
        while(!impl_->stop_requested.load(std::memory_order_relaxed)){
            const int n = ::epoll_wait(impl_->epoll_fd, events, kMaxEvents,
                                       static_cast<int>(options_.recv_timeout_ms));
            if(n < 0){
                if(errno == EINTR){
                    continue;
                }
                // IO 线程不写 error_（避免与主线程读竞争）；计入 rx_errors 后退出循环
                rx_errors_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            for(int i=0;i<n;++i){
                if(events[i].data.fd != impl_->fd){
                    continue;
                }
                // 水平触发：一次事件读一个 datagram；还有数据时 epoll 会再次唤醒
                sockaddr_in src_addr{};
                iovec iov{};
                iov.iov_base = buffer.data();
                iov.iov_len = buffer.size();
                msghdr msg{};
                msg.msg_name = &src_addr;
                msg.msg_namelen = sizeof(src_addr);
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;

                const ssize_t len = ::recvmsg(impl_->fd, &msg, 0);
                if(len < 0){
                    if(errno == EINTR){
                        continue;
                    }
                    if(errno == EAGAIN || errno == EWOULDBLOCK){
                        continue;
                    }
                    rx_errors_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if((msg.msg_flags & MSG_TRUNC) != 0){
                    oversize_dropped_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const base::PeerId peer_id =
                    make_udp_peer_id(ntohl(src_addr.sin_addr.s_addr),
                                     ntohs(src_addr.sin_port));
                rx_datagrams_.fetch_add(1, std::memory_order_relaxed);
                if(on_datagram_){
                    on_datagram_(peer_id, buffer.data(), static_cast<std::size_t>(len));
                }
            }
        }
    }

    bool UdpServer::send(base::PeerId peer, const std::uint8_t *data, std::size_t len){
        if (!running_.load(std::memory_order_acquire))
        {
            return false;
        }
        std::uint32_t ipv4_host_order=0;
        std::uint16_t port=0;
        if(!udp_endpoint_of(peer, ipv4_host_order, port)){
            return false;
        }
        if(data == nullptr && len > 0){
            return false;
        }
        if(len == 0){
            return false;
        }
        sockaddr_in dest_addr{};
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(port);
        dest_addr.sin_addr.s_addr = htonl(ipv4_host_order);

        // 与 stop() 的 close(fd) 互斥：close 等待在途 sendto 完成，避免 fd 复用窗口
        std::lock_guard<std::mutex> lock(impl_->fd_mu);
        if (!running_.load(std::memory_order_acquire) || impl_->fd < 0)
        {
            return false;
        }
        ssize_t sent_len = ::sendto(impl_->fd, data, len, 0,
                                    reinterpret_cast<sockaddr*>(&dest_addr), sizeof(dest_addr));
        if(sent_len < 0 || static_cast<std::size_t>(sent_len) != len){
            return false;
        }
        tx_datagrams_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void UdpServer::on_datagram(DatagramHandler handler)
    {
        if (started_.load(std::memory_order_acquire))
        {
            error_ = "cannot change handler after start";
            return;
        }
        on_datagram_ = std::move(handler);
    }

    void UdpServer::stop(){
        // 无论 running_ 状态都尝试清理：start 失败/线程自行退出后 fd 可能还在
        impl_->stop_requested.store(true, std::memory_order_relaxed);
        running_.store(false, std::memory_order_release);
        if (thread_.joinable())
        {
            thread_.join();
        }
        // join 后接收线程不再访问 fd；与并发的 send() 互斥关闭
        std::lock_guard<std::mutex> lock(impl_->fd_mu);
        if (impl_->epoll_fd >= 0)
        {
            ::close(impl_->epoll_fd);
            impl_->epoll_fd = -1;
        }
        if (impl_->fd >= 0)
        {
            ::close(impl_->fd);
            impl_->fd = -1;
        }
        port_.store(0, std::memory_order_release);
    }

    UdpServer::Stats UdpServer::stats() const
    {
        Stats result;
        result.rx_datagrams = rx_datagrams_.load(std::memory_order_relaxed);
        result.rx_errors = rx_errors_.load(std::memory_order_relaxed);
        result.tx_datagrams = tx_datagrams_.load(std::memory_order_relaxed);
        result.oversize_dropped = oversize_dropped_.load(std::memory_order_relaxed);
        return result;
    }

}