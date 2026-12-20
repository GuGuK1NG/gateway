// SPDX-License-Identifier: MIT
//
//  TcpServer 实现
//
//  ┌───────────────────────────────────────────────────────────────────┐
//  │  M3.1 已完成：start / accept / handle_read / parse_frames / send /  │
//  │              handle_write / close_conn / stop / stats（89 checks）   │
//  │  M3.2.7 待补：Raw 帧模式（on_stream + rbuf 不累积 + send 原样发）、  │
//  │              跨线程 close()（pending_close + IO 线程回收）            │
//  │  指引：docs/M3.2.7_core与TCP整合讨论.md §2.1 / docs/M3.1_第45步指引.md │
//  └───────────────────────────────────────────────────────────────────┘
//
//  锁的约定：
//    Impl::mu 保护 by_fd、id_to_fd、以及每个 Conn 的 rbuf / wbuf。
//    **绝不在持锁期间调用用户回调**（on_frame / on_stream / on_connect / on_close）——
//    否则回调里再调 send() 会自锁死。
//    Raw 模式下 on_stream 必须在锁外调用，返回 false 后的 close_conn 也必须在锁外。
//
//  对应的验收：test_tcp_server {sticky,partial,echo,stats,large,oversized}

#include "gateway/net/tcp_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gateway::net
{

    namespace
    {
        constexpr int kMaxEvents = 64;
        constexpr int kEpollTimeoutMs = 100;
        constexpr std::size_t kReadChunk = 4096;
    }

    struct TcpServer::Impl
    {
        struct Conn
        {
            int fd = -1;
            ConnectionId id = 0;
            std::vector<std::uint8_t> rbuf; // 读缓冲：解决粘包/半包
            std::vector<std::uint8_t> wbuf; // 写缓冲：EAGAIN 时暂存（你来实现）
            bool want_write = false;        // 当前是否挂着 EPOLLOUT（你来实现）
        };

        int listen_fd = -1;
        int epoll_fd = -1;
        std::atomic<bool> stop_requested{false};

        ConnectionId next_id = 1;
        std::unordered_map<int, std::unique_ptr<Conn>> by_fd;
        std::unordered_map<ConnectionId, int> id_to_fd;
        mutable std::mutex mu;

        std::uint64_t accepted = 0;
        std::uint64_t closed = 0;
        std::uint64_t bytes_in = 0;
        std::uint64_t bytes_out = 0;
        std::uint64_t frames_in = 0;
        std::uint64_t frames_out = 0;

        // 写失败（EPIPE / ECONNRESET 等）的连接，锁外统一关闭。
        // 不能在持锁时直接调 close_conn —— 它要拿同一把 mu，std::mutex 不可重入。
        std::vector<int> dead_fds;
        // 跨线程 close() 的连接，锁外统一关闭。
        std::vector<ConnectionId> pending_close;

        //处理慢客户端
        std::uint64_t write_overflow = 0;

        /// 把 wbuf 里的数据尽量发出去。**调用方必须已持有 mu。**
        /// 返回 false 表示连接已坏（已记入 dead_fds，等锁外关闭）。
        bool flush_locked(Conn &c)
        {
            while (!c.wbuf.empty())
            {
                // MSG_NOSIGNAL：对端已关闭时返回 EPIPE，而不是发 SIGPIPE 杀进程
                const ssize_t n = ::send(c.fd, c.wbuf.data(), c.wbuf.size(), MSG_NOSIGNAL);

                if (n > 0)
                {
                    c.wbuf.erase(c.wbuf.begin(),
                                 c.wbuf.begin() + static_cast<std::ptrdiff_t>(n));
                    bytes_out += static_cast<std::uint64_t>(n);
                    continue;
                }

                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                {
                    // 内核发送缓冲满了：挂 EPOLLOUT，剩下的交给 IO 线程
                    if (!c.want_write)
                    {
                        epoll_event ev{};
                        ev.events = EPOLLIN | EPOLLOUT;
                        ev.data.fd = c.fd;
                        ::epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c.fd, &ev);
                        c.want_write = true;
                    }
                    return true; // 数据还在 wbuf 里，不算失败
                }

                if (n < 0 && errno == EINTR)
                {
                    continue;
                }

                // 真错误：标记待关，交给锁外处理
                c.wbuf.clear();
                dead_fds.push_back(c.fd);
                return false;
            }

            // wbuf 空了：必须摘掉 EPOLLOUT。
            // 不摘的话 socket 空闲时"可写"恒为真，epoll 会一直返回它 → CPU 打满
            if (c.want_write)
            {
                epoll_event ev{};
                ev.events = EPOLLIN;
                ev.data.fd = c.fd;
                ::epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c.fd, &ev);
                c.want_write = false;
            }
            return true;
        }
    };

    TcpServer::TcpServer(Options options)
        : impl_(std::make_unique<Impl>()), options_(std::move(options))
    {
    }

    TcpServer::~TcpServer()
    {
        stop();
    }

    void TcpServer::on_frame(FrameHandler handler)
    {
        on_frame_ = std::move(handler);
    }

    void TcpServer::on_connect(ConnectionHandler handler)
    {
        on_connect_ = std::move(handler);
    }

    void TcpServer::on_close(ConnectionHandler handler)
    {
        on_close_ = std::move(handler);
    }

    void TcpServer::on_stream(StreamHandler handler)
    {
        // M3.2.7：Raw 模式字节流回调（实现由你补；见 docs/M3.2.7_core与TCP整合讨论.md §2.1）
        on_stream_ = std::move(handler);
    }

    void TcpServer::close(ConnectionId id)
    {
        // 请求关闭：把 id 放进 pending_close，由 IO 线程在下一轮 epoll 返回后
        // （包括超时 n==0）锁外统一 close_conn。未知 id 直接 no-op。
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (impl_->id_to_fd.find(id) == impl_->id_to_fd.end())
        {
            return;
        }
        impl_->pending_close.push_back(id);
    }

    bool TcpServer::start()
    {
        // M3.2.7：Raw 模式要求 on_stream / on_connect / on_close 都已设置。
        // 检查放在 started_ 之前：失败不消耗"只能启动一次"的机会（补齐后可以重试）。
        if (options_.framing == Options::Framing::Raw &&
            (!on_stream_ || !on_connect_ || !on_close_))
        {
            return false;
        }

        // 只允许启动一次。started_ 永不复位（stop 会复位 running_，但不能复位它）
        if (started_.exchange(true))
        {
            return false;
        }

        const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0)
        {
            started_.store(false);
            return false;
        }

        int on = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(options_.port);
        if (::inet_pton(AF_INET, options_.bind_addr.c_str(), &addr.sin_addr) != 1)
        {
            ::close(listen_fd);
            started_.store(false);
            return false;
        }

        if (::bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
        {
            ::close(listen_fd);
            started_.store(false);
            return false;
        }
        if (::listen(listen_fd, options_.backlog) < 0)
        {
            ::close(listen_fd);
            started_.store(false);
            return false;
        }

        // port == 0 时内核分配了真实端口，必须查出来
        sockaddr_in actual{};
        socklen_t len = sizeof(actual);
        if (::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&actual), &len) == 0)
        {
            port_.store(ntohs(actual.sin_port));
        }

        const int flags = ::fcntl(listen_fd, F_GETFL, 0);
        ::fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);

        const int epfd = ::epoll_create1(0);
        if (epfd < 0)
        {
            ::close(listen_fd);
            started_.store(false);
            return false;
        }

        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = listen_fd;
        if (::epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev) < 0)
        {
            ::close(epfd);
            ::close(listen_fd);
            started_.store(false);
            return false;
        }

        impl_->listen_fd = listen_fd;
        impl_->epoll_fd = epfd;
        impl_->stop_requested.store(false);

        running_.store(true);
        thread_ = std::thread([this]
                              { io_loop(); });
        return true;
    }

    ConnectionId TcpServer::find_id(int fd)
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        const auto it = impl_->by_fd.find(fd);
        return it == impl_->by_fd.end() ? 0 : it->second->id;
    }

    void TcpServer::io_loop()
    {
        // 必须是数组：epoll_wait 的第二个参数是出参数组，
        // maxevents 不能超过数组长度，否则内核越界写。
        epoll_event events[kMaxEvents];

        while (!impl_->stop_requested.load(std::memory_order_relaxed))
        {
            const int n = ::epoll_wait(impl_->epoll_fd, events, kMaxEvents, kEpollTimeoutMs);

            if (n < 0 && errno != EINTR)
            {
                break;
            }
            // n == 0（超时）和 EINTR 都不能 continue 跳过下面的 reap：
            // 慢客户端被标记后，socket 写阻塞且对方无数据，epoll 会一直超时，
            // 若在超时分支 continue，dead_fds 里的连接就永远关不掉。

            for (int i = 0; i < n; ++i)
            {
                const int fd = events[i].data.fd;

                if (fd == impl_->listen_fd)
                {
                    accept_all();
                    continue;
                }

                const std::uint32_t mask = events[i].events;
                bool closed = false;

                if ((mask & EPOLLIN) != 0)
                {
                    handle_read(fd);
                    // handle_read 可能已经关掉连接，后面的写不能再碰
                    closed = (find_id(fd) == 0);
                }
                if (!closed && (mask & EPOLLOUT) != 0)
                {
                    handle_write(fd);
                }
            }

            // 回收写失败的连接：必须在锁外、且在事件循环之外做，
            // 因为 close_conn 自己要拿 mu。
            std::vector<int> dead;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                dead.swap(impl_->dead_fds);
            }
            for (const int dead_fd : dead)
            {
                const ConnectionId dead_id = find_id(dead_fd);
                if (dead_id != 0)
                {
                    close_conn(dead_id);
                }
            }
            std::vector<ConnectionId> pending;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                pending.swap(impl_->pending_close);
            }
            for(const ConnectionId& pending_id : pending){
                close_conn(pending_id);
            }

        }
    }

    void TcpServer::accept_all()
    {
        for (;;)
        {
            const int cfd = ::accept4(impl_->listen_fd, nullptr, nullptr, SOCK_NONBLOCK);

            if (cfd < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break; // 接完了
                }
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }

            epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.fd = cfd;
            if (::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_ADD, cfd, &ev) < 0)
            {
                ::close(cfd);
                continue;
            }

            ConnectionId id = 0;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                if (impl_->by_fd.size() >= options_.max_connections)
                {
                    ::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_DEL, cfd, nullptr);
                    ::close(cfd);
                    continue;
                }

                auto conn = std::make_unique<Impl::Conn>();
                conn->fd = cfd;
                conn->id = impl_->next_id++;

                id = conn->id;
                impl_->by_fd.emplace(cfd, std::move(conn));
                impl_->id_to_fd.emplace(id, cfd);
                ++impl_->accepted;
            }

            if (on_connect_)
            {
                on_connect_(id); // 出锁再回调
            }
        }
    }

    void TcpServer::handle_read(int fd)
    {
        char buf[kReadChunk];

        // ---- Raw 模式：字节流原样交给 on_stream，不碰 rbuf、不调 parse_frames ----
        if (options_.framing == Options::Framing::Raw)
        {
            for (;;)
            {
                const ssize_t n = ::read(fd, buf, sizeof(buf));

                if (n > 0)
                {
                    ConnectionId id = 0;
                    {
                        std::lock_guard<std::mutex> lock(impl_->mu);
                        const auto it = impl_->by_fd.find(fd);
                        if (it == impl_->by_fd.end())
                        {
                            return; // 已被关闭
                        }
                        id = it->second->id;
                        impl_->bytes_in += static_cast<std::uint64_t>(n);
                        ++(impl_->frames_in);
                    }

                    // 回调必须在锁外；返回 false → 关闭该连接
                    if (on_stream_ &&
                        !on_stream_(id, reinterpret_cast<const std::uint8_t *>(buf),
                                    static_cast<std::size_t>(n)))
                    {
                        close_conn(id);
                        return;
                    }
                    continue; // 可能还有数据
                }

                if (n == 0)
                {
                    // 对端关闭
                    const ConnectionId id = find_id(fd);
                    if (id != 0)
                    {
                        close_conn(id);
                    }
                    return;
                }

                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    return; // 读干净了
                }
                if (errno == EINTR)
                {
                    continue;
                }

                const ConnectionId id = find_id(fd);
                if (id != 0)
                {
                    close_conn(id);
                }
                return;
            }
        }

        // ---- LengthPrefix 模式（M3.1 行为不变）----
        for (;;)
        {
            const ssize_t n = ::read(fd, buf, sizeof(buf));

            if (n > 0)
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                const auto it = impl_->by_fd.find(fd);
                if (it == impl_->by_fd.end())
                {
                    return; // 已被关闭
                }
                it->second->rbuf.insert(it->second->rbuf.end(), buf, buf + n);
                impl_->bytes_in += static_cast<std::uint64_t>(n);
                continue; // 可能还有
            }

            if (n == 0)
            {
                // 对端关闭
                const ConnectionId id = find_id(fd);
                if (id != 0)
                {
                    close_conn(id);
                }
                return;
            }

            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                break; // 读干净了
            }
            if (errno == EINTR)
            {
                continue;
            }

            const ConnectionId id = find_id(fd);
            if (id != 0)
            {
                close_conn(id);
            }
            return;
        }

        const ConnectionId id = find_id(fd);
        if (id != 0)
        {
            parse_frames(id);
        }
    }

    // =========================================================================
    //  从 rbuf 切出完整帧（LengthPrefix 模式）
    // =========================================================================
    //
    //  输入：id。数据已经在 Conn::rbuf 里。
    //  输出：无返回值；副作用是调 on_frame()、可能 close_conn()、累加 frames_in。
    //  长度前缀超过 max_frame_size 时必须断开（否则无法重新同步，且防内存攻击）。
    //  回调里可能关掉连接，不能跨回调持有 Conn*。
    //
    void TcpServer::parse_frames(ConnectionId id)
    {
        for (;;)
        {
            std::vector<std::uint8_t> payload;
            bool oversize = false;
            bool on_frame = false;
            {

                std::size_t size = 0;
                std::lock_guard<std::mutex> lock(impl_->mu);
                auto fd = impl_->id_to_fd.find(id);
                if (fd == impl_->id_to_fd.end())
                {
                    return;
                }
                auto it = impl_->by_fd.find(fd->second);
                if (it == impl_->by_fd.end())
                {
                    return;
                }
                Impl::Conn &conn = *it->second;
                size = conn.rbuf.size();
                if (size < 4)
                {
                    return;
                }
                std::uint32_t be = 0;
                memcpy(&be, conn.rbuf.data(), 4);
                const std::uint32_t len = ntohl(be);
                if (len > options_.max_frame_size)
                {
                    oversize = true;
                }

                else
                {
                    // 用 size_t 计算：len 是 uint32_t，4 + len 在 uint32_t 里可能回绕
                    const std::size_t total =
                        std::size_t{4} + static_cast<std::size_t>(len);
                    if (size < total)
                    {
                        return;
                    }
                    payload.assign(conn.rbuf.begin() + 4,
                                   conn.rbuf.begin() + 4 + static_cast<std::ptrdiff_t>(len));
                    conn.rbuf.erase(conn.rbuf.begin(),
                                    conn.rbuf.begin() + static_cast<std::ptrdiff_t>(total));
                    ++(impl_->frames_in);
                    on_frame = true;
                }
            }
            if (oversize)
            {
                close_conn(id);
                return;
            }
            if (on_frame && on_frame_)
            {
                on_frame_(id, payload.data(), payload.size());
            }
        }
    }
    // =========================================================================
    //  发送
    // =========================================================================
    //
    //  契约：false = 连接不存在/已关闭，或写缓冲超限；true = 已入队（不代表已发出）
    //  LengthPrefix：自动加 4 字节长度前缀；Raw：原样发送
    //  send() 内部在锁内 flush，并在锁外处理 dead_fds（见 io_loop）
    //
    bool TcpServer::send(ConnectionId id, const void *data, std::size_t len)
    {
        if (data == nullptr && len > 0)
        {
            return false;
        }

        std::lock_guard<std::mutex> lock(impl_->mu);

        // 两次查表：id → fd → Conn
        const auto it = impl_->id_to_fd.find(id);
        if (it == impl_->id_to_fd.end())
        {
            return false;
        }
        const auto fit = impl_->by_fd.find(it->second);
        if (fit == impl_->by_fd.end())
        {
            return false;
        }
        Impl::Conn &conn = *fit->second;

        if (options_.framing == Options::Framing::Raw)
        {
            // Raw：原样发送，不加 4 字节长度前缀；len==0 为 no-op
            if (len == 0)
            {
                return true;
            }
            const auto *bytes = static_cast<const std::uint8_t *>(data);
            conn.wbuf.insert(conn.wbuf.end(), bytes, bytes + len);
        }
        else
        {
            // LengthPrefix：拼 [4 字节大端长度][payload]，和客户端的 send_frame 对称
            const std::uint32_t be = htonl(static_cast<std::uint32_t>(len));
            const auto *prefix = reinterpret_cast<const std::uint8_t *>(&be);
            conn.wbuf.insert(conn.wbuf.end(), prefix, prefix + 4);

            if (len > 0)
            {
                const auto *bytes = static_cast<const std::uint8_t *>(data);
                conn.wbuf.insert(conn.wbuf.end(), bytes, bytes + len);
            }
        }

        // 立刻尝试发出去。持锁是为了防止两个线程同时往同一个 socket 写 ——
        // 那会让两个帧的字节交错，接收端解析全乱。
        const bool ok = impl_->flush_locked(conn);
        if(conn.wbuf.size()>options_.max_write_buffer_bytes){
            ++(impl_->write_overflow);
            impl_->dead_fds.push_back(it->second);
            return false;
        }
        else if(ok)
        {
            ++impl_->frames_out;
            return ok;
        }
        else{
            return false;
        }
    }

    void TcpServer::handle_write(int fd)
    {
        std::lock_guard<std::mutex> lock(impl_->mu);

        const auto it = impl_->by_fd.find(fd);
        if (it == impl_->by_fd.end())
        {
            return;
        }

        // 失败时 flush_locked 已把 fd 记进 dead_fds，io_loop 会负责关闭
        (void)impl_->flush_locked(*it->second);
    }

    void TcpServer::close_conn(ConnectionId id)
    {
        // 顺序：先摘表 → 摘 epoll → 回调 → 关 fd
        std::unique_ptr<Impl::Conn> conn;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);

            const auto it = impl_->id_to_fd.find(id);
            if (it == impl_->id_to_fd.end())
            {
                return; // 已经关过了
            }
            const int fd = it->second;
            impl_->id_to_fd.erase(it);

            const auto fit = impl_->by_fd.find(fd);
            if (fit != impl_->by_fd.end())
            {
                conn = std::move(fit->second);
                impl_->by_fd.erase(fit);
            }
            ++impl_->closed;
        }

        if (!conn)
        {
            return;
        }

        ::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_DEL, conn->fd, nullptr);

        if (on_close_)
        {
            on_close_(id); // 出锁回调；此时表里已经没有它，回调里 send(id) 会安全返回 false
        }

        ::close(conn->fd);
    }

    void TcpServer::stop()
    {
        if (!running_.exchange(false))
        {
            return;
        }

        // 先置标志再 join：反过来会死锁
        impl_->stop_requested.store(true, std::memory_order_relaxed);

        if (thread_.joinable())
        {
            thread_.join();
        }

        std::vector<ConnectionId> ids;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            ids.reserve(impl_->id_to_fd.size());
            for (const auto &item : impl_->id_to_fd)
            {
                ids.push_back(item.first);
            }
            impl_->pending_close.clear();
        }
        for (const ConnectionId id : ids)
        {
            close_conn(id);
        }

        if (impl_->epoll_fd >= 0)
        {
            ::close(impl_->epoll_fd);
            impl_->epoll_fd = -1;
        }
        if (impl_->listen_fd >= 0)
        {
            ::close(impl_->listen_fd);
            impl_->listen_fd = -1;
        }
    }

    TcpServer::Stats TcpServer::stats() const
    {
        std::lock_guard<std::mutex> lock(impl_->mu);

        Stats result;
        result.accepted = impl_->accepted;
        result.closed = impl_->closed;
        result.bytes_in = impl_->bytes_in;
        result.bytes_out = impl_->bytes_out;
        result.frames_in = impl_->frames_in;
        result.frames_out = impl_->frames_out;
        result.write_overflow = impl_->write_overflow;
        result.connections = impl_->by_fd.size();
        return result;
    }

} // namespace gateway::net